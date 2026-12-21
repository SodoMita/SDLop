/* SDLop - surface locking, flip, scale/rotate wrappers and format
   conversion (SDL_surface.h). Split from SDL_surface.c. */
#include "internal/sdlop_internal.h"
#include "internal/sdlop_pixels.h"
#include "internal/sdlop_surface.h"

#include <stdint.h>

#define CHECK_PARAM(invalid) if (invalid)

/* pixel packing helpers from SDL3's SDL_blit.h */
#define ARGB8888_FROM_RGBA(Pixel, r, g, b, a) { Pixel = (a << 24) | (r << 16) | (g << 8) | b; }
#define RGBA8888_FROM_RGBA(Pixel, r, g, b, a) { Pixel = (r << 24) | (g << 16) | (b << 8) | a; }
#define RGBA_FROM_RGBA8888(Pixel, r, g, b, a) { r = (Pixel >> 24); g = ((Pixel >> 16) & 0xFF); b = ((Pixel >> 8) & 0xFF); a = (Pixel & 0xFF); }
#define RGBA_FROM_ARGB8888(Pixel, r, g, b, a) { r = ((Pixel >> 16) & 0xFF); g = ((Pixel >> 8) & 0xFF); b = (Pixel & 0xFF); a = (Pixel >> 24); }
#undef SDL_assert
#define SDL_assert(x) ((void)0)

/*
 * Lock a surface to directly access the pixels
 */
bool SDL_LockSurface(SDL_Surface *surface)
{
    CHECK_PARAM(!SDL_SurfaceValid(surface)) {
        return SDL_InvalidParamError("surface");
    }

    if (!SI(surface)->locked) {
    }

    // Increment the surface lock count, for recursive locks
    ++SI(surface)->locked;
    surface->flags |= SDL_SURFACE_LOCKED;
    SDLOP_UpdateSurfaceLockFlag(surface);

    // Ready to go..
    return true;
}

/*
 * Unlock a previously locked surface
 */
void SDL_UnlockSurface(SDL_Surface *surface)
{
    if (!SDL_SurfaceValid(surface)) {
        return;
    }

    // Only perform an unlock if we are locked
    if (!SI(surface)->locked || (--SI(surface)->locked > 0)) {
        return;
    }

    surface->flags &= ~SDL_SURFACE_LOCKED;
    SDLOP_UpdateSurfaceLockFlag(surface);
}

static bool SDL_FlipSurfaceHorizontal(SDL_Surface *surface)
{
    Uint8 *row, *a, *b, *tmp;
    int i, j, bpp;

    if (SDL_BITSPERPIXEL(surface->format) < 8) {
        // We could implement this if needed, but we'd have to flip sets of bits within a byte
        return SDL_Unsupported();
    }

    if (surface->h <= 0) {
        return true;
    }

    if (surface->w <= 1) {
        return true;
    }

    bpp = SDL_BYTESPERPIXEL(surface->format);
    row = (Uint8 *)surface->pixels;
    tmp = (Uint8 *)SDL_malloc((size_t)surface->pitch);
    if (!tmp) {
        return false;
    }
    for (i = surface->h; i--; ) {
        a = row;
        b = a + (surface->w - 1) * bpp;
        for (j = surface->w / 2; j--; ) {
            SDL_memcpy(tmp, a, bpp);
            SDL_memcpy(a, b, bpp);
            SDL_memcpy(b, tmp, bpp);
            a += bpp;
            b -= bpp;
        }
        row += surface->pitch;
    }
    SDL_free(tmp);
    return true;
}

static bool SDL_FlipSurfaceVertical(SDL_Surface *surface)
{
    Uint8 *a, *b, *tmp;
    int i;

    if (surface->h <= 1) {
        return true;
    }

    a = (Uint8 *)surface->pixels;
    b = a + (surface->h - 1) * surface->pitch;
    tmp = (Uint8 *)SDL_malloc((size_t)surface->pitch);
    if (!tmp) {
        return false;
    }
    for (i = surface->h / 2; i--; ) {
        SDL_memcpy(tmp, a, surface->pitch);
        SDL_memcpy(a, b, surface->pitch);
        SDL_memcpy(b, tmp, surface->pitch);
        a += surface->pitch;
        b -= surface->pitch;
    }
    SDL_free(tmp);
    return true;
}

bool SDL_FlipSurface(SDL_Surface *surface, SDL_FlipMode flip)
{
    CHECK_PARAM(!SDL_SurfaceValid(surface)) {
        return SDL_InvalidParamError("surface");
    }
    if (!surface->pixels) {
        return true;
    }

    bool result = true;
    switch (flip) {
    case SDL_FLIP_HORIZONTAL:
        result = SDL_FlipSurfaceHorizontal(surface);
        break;
    case SDL_FLIP_VERTICAL:
        result = SDL_FlipSurfaceVertical(surface);
        break;
    case SDL_FLIP_HORIZONTAL_AND_VERTICAL:
        result &= SDL_FlipSurfaceHorizontal(surface);
        result &= SDL_FlipSurfaceVertical(surface);
        break;
    default:
        result = SDL_InvalidParamError("flip");
        break;
    }
    return result;
}

static SDL_Surface *SDL_ConvertSurfaceRectAndColorspace(SDL_Surface *surface, const SDL_Rect *rect, SDL_PixelFormat format, SDL_Palette *palette, SDL_Colorspace colorspace, SDL_PropertiesID props)
{
    SDL_Palette *temp_palette = NULL;
    SDL_Surface *convert = NULL;
    SDL_Colorspace src_colorspace;
    Uint32 copy_flags;
    SDL_Color copy_color;
    SDL_Rect bounds;
    bool result;
    bool palette_ck_transform = false;
    Uint8 palette_ck_value = 0;
    Uint8 *palette_saved_alpha = NULL;
    int palette_saved_alpha_ncolors = 0;

    CHECK_PARAM(!SDL_SurfaceValid(surface)) {
        SDL_InvalidParamError("surface");
        goto error;
    }

    CHECK_PARAM(format == SDL_PIXELFORMAT_UNKNOWN) {
        SDL_InvalidParamError("format");
        goto error;
    }

    // Set the bounds of the new surface
    bounds.x = 0;
    bounds.y = 0;
    bounds.w = surface->w;
    bounds.h = surface->h;
    if (rect) {
        bounds.w = rect->w;
        bounds.h = rect->h;
    } else {
        rect = &bounds;
    }

    // Check for empty destination palette! (results in empty image)
    if (palette) {
        int i;
        for (i = 0; i < palette->ncolors; ++i) {
            if ((palette->colors[i].r != 0xFF) || (palette->colors[i].g != 0xFF) || (palette->colors[i].b != 0xFF)) {
                break;
            }
        }
        if (i == palette->ncolors) {
            SDL_SetError("Empty destination palette");
            goto error;
        }
    } else if (SDL_ISPIXELFORMAT_INDEXED(format)) {
        // Create a dither palette for conversion
        temp_palette = SDL_CreatePalette(1 << SDL_BITSPERPIXEL(format));
        if (temp_palette) {
            SDLOP_DitherPalette(temp_palette);
            palette = temp_palette;
        }
    }

    src_colorspace = SI(surface)->colorspace;

    // Create a new surface with the desired format
    if (surface->pixels || SDL_MUSTLOCK(surface)) {
        convert = SDL_CreateSurface(rect->w, rect->h, format);
    } else {
        convert = SDL_CreateSurfaceFrom(rect->w, rect->h, format, NULL, 0);
    }
    if (!convert) {
        goto error;
    }
    if (SDL_ISPIXELFORMAT_INDEXED(format)) {
        SDL_SetSurfacePalette(convert, palette);
    }

    if (colorspace == SDL_COLORSPACE_UNKNOWN) {
        colorspace = src_colorspace;
    }
    SDL_SetSurfaceColorspace(convert, colorspace);

    if (SDL_ISPIXELFORMAT_FOURCC(format) || SDL_ISPIXELFORMAT_FOURCC(surface->format)) {
        SDL_SetError("SDLop does not support FOURCC (YUV) surfaces");
        goto error;
    }

    // Save the original copy flags
    copy_flags = SI(surface)->map.info.flags;
    copy_color.r = SI(surface)->map.info.r;
    copy_color.g = SI(surface)->map.info.g;
    copy_color.b = SI(surface)->map.info.b;
    copy_color.a = SI(surface)->map.info.a;
    SI(surface)->map.info.r = 0xFF;
    SI(surface)->map.info.g = 0xFF;
    SI(surface)->map.info.b = 0xFF;
    SI(surface)->map.info.a = 0xFF;
    SI(surface)->map.info.flags = (copy_flags & (SDL_COPY_RLE_COLORKEY | SDL_COPY_RLE_ALPHAKEY));
    SDL_InvalidateMap(&SI(surface)->map);

    /* Source surface has a palette with no real alpha (0 or OPAQUE).
     * Destination format has alpha.
     * -> set alpha channel to be opaque */
    if (SI(surface)->palette && SDL_ISPIXELFORMAT_ALPHA(format)) {
        bool set_opaque = false;

        bool is_opaque, has_alpha_channel;
        SDLOP_DetectPalette(SI(surface)->palette, &is_opaque, &has_alpha_channel);

        if (is_opaque) {
            if (!has_alpha_channel) {
                set_opaque = true;
            }
        }

        // Set opaque and backup palette alpha values
        if (set_opaque) {
            int i;
            palette_saved_alpha_ncolors = SI(surface)->palette->ncolors;
            if (palette_saved_alpha_ncolors > 0) {
                palette_saved_alpha = (Uint8 *)SDL_malloc((size_t)palette_saved_alpha_ncolors);
                if (palette_saved_alpha) {
                    for (i = 0; i < palette_saved_alpha_ncolors; i++) {
                        palette_saved_alpha[i] = SI(surface)->palette->colors[i].a;
                        SI(surface)->palette->colors[i].a = SDL_ALPHA_OPAQUE;
                    }
                }
            }
        }
    }

    // Transform colorkey to alpha. for cases where source palette has duplicate values, and colorkey is one of them
    if (copy_flags & SDL_COPY_COLORKEY) {
        if (SI(surface)->palette && !palette) {
            palette_ck_transform = true;
            palette_ck_value = SI(surface)->palette->colors[SI(surface)->map.info.colorkey].a;
            SI(surface)->palette->colors[SI(surface)->map.info.colorkey].a = SDL_ALPHA_TRANSPARENT;
        }
    }

    if (surface->pixels || SDL_MUSTLOCK(surface)) {
        result = SDL_BlitSurfaceUnchecked(surface, rect, convert, &bounds);
    } else {
        result = true;
    }

    // Restore colorkey alpha value
    if (palette_ck_transform) {
        SI(surface)->palette->colors[SI(surface)->map.info.colorkey].a = palette_ck_value;
    }

    // Restore palette alpha values
    if (palette_saved_alpha) {
        int i;
        for (i = 0; i < palette_saved_alpha_ncolors; i++) {
            SI(surface)->palette->colors[i].a = palette_saved_alpha[i];
        }
        SDL_free(palette_saved_alpha);
    }

    // Clean up the original surface, and update converted surface
    SI(convert)->map.info.r = copy_color.r;
    SI(convert)->map.info.g = copy_color.g;
    SI(convert)->map.info.b = copy_color.b;
    SI(convert)->map.info.a = copy_color.a;
    SI(convert)->map.info.flags =
        (copy_flags &
         ~(SDL_COPY_COLORKEY | SDL_COPY_BLEND | SDL_COPY_RLE_DESIRED | SDL_COPY_RLE_COLORKEY |
           SDL_COPY_RLE_ALPHAKEY));
    SI(surface)->map.info.r = copy_color.r;
    SI(surface)->map.info.g = copy_color.g;
    SI(surface)->map.info.b = copy_color.b;
    SI(surface)->map.info.a = copy_color.a;
    SI(surface)->map.info.flags = copy_flags;
    SDL_InvalidateMap(&SI(surface)->map);

    // SDL_BlitSurfaceUnchecked failed, and so the conversion
    if (!result) {
        goto error;
    }

    if (copy_flags & SDL_COPY_COLORKEY) {
        bool set_colorkey_by_color = false;
        bool convert_colorkey = true;

        if (SI(surface)->palette) {
            if (palette &&
                SI(surface)->palette->ncolors <= palette->ncolors &&
                (SDL_memcmp(SI(surface)->palette->colors, palette->colors,
                            SI(surface)->palette->ncolors * sizeof(SDL_Color)) == 0)) {
                // The palette is identical, just set the same colorkey
                SDL_SetSurfaceColorKey(convert, true, SI(surface)->map.info.colorkey);
            } else if (!palette) {
                if (SDL_ISPIXELFORMAT_ALPHA(format)) {
                    // No need to add the colorkey, transparency is in the alpha channel
                } else {
                    // Only set the colorkey information
                    set_colorkey_by_color = true;
                    convert_colorkey = false;
                }
            } else {
                set_colorkey_by_color = true;
            }
        } else {
            set_colorkey_by_color = true;
        }

        if (set_colorkey_by_color) {
            SDL_Surface *tmp;
            SDL_Surface *tmp2;
            int converted_colorkey = 0;

            // Create a dummy surface to get the colorkey converted
            tmp = SDL_CreateSurface(1, 1, surface->format);
            if (!tmp) {
                goto error;
            }

            // Share the palette, if any
            if (SI(surface)->palette) {
                SDL_SetSurfacePalette(tmp, SI(surface)->palette);
            }

            SDL_FillSurfaceRect(tmp, NULL, SI(surface)->map.info.colorkey);

            SI(tmp)->map.info.flags &= ~SDL_COPY_COLORKEY;

            // Conversion of the colorkey
            tmp2 = SDL_ConvertSurfaceAndColorspace(tmp, format, palette, colorspace, props);
            if (!tmp2) {
                SDL_DestroySurface(tmp);
                goto error;
            }

            // Get the converted colorkey
            SDL_memcpy(&converted_colorkey, tmp2->pixels, SI(tmp2)->fmt->bytes_per_pixel);

            SDL_DestroySurface(tmp);
            SDL_DestroySurface(tmp2);

            // Set the converted colorkey on the new surface
            SDL_SetSurfaceColorKey(convert, true, converted_colorkey);

            // This is needed when converting for 3D texture upload
            if (convert_colorkey) {
                SDLOP_ConvertColorkeyToAlpha(convert, true);
            }
        }
    }

    if (temp_palette) {
        SDL_DestroyPalette(temp_palette);
    }

    SDL_SetSurfaceClipRect(convert, &SI(surface)->clip_rect);

    /* Enable alpha blending by default if the new surface has an
     * alpha channel or alpha modulation */
    if (SDL_ISPIXELFORMAT_ALPHA(format) ||
        (copy_flags & SDL_COPY_MODULATE_ALPHA)) {
        SDL_SetSurfaceBlendMode(convert, SDL_BLENDMODE_BLEND);
    }
    if (copy_flags & SDL_COPY_RLE_DESIRED) {
        SDL_SetSurfaceRLE(convert, true);
    }

    // Copy alternate images
    for (int i = 0; i < SI(surface)->num_images; ++i) {
        if (!SDL_AddSurfaceAlternateImage(convert, SI(surface)->images[i])) {
            goto error;
        }
    }

    // Copy properties
    if (SI(surface)->props) {
        if (!SDL_CopyProperties(SI(surface)->props, SDL_GetSurfaceProperties(convert))) {
            goto error;
        }

        // Make sure the new surface doesn't reference an old SDL2 surface.
        SDL_ClearProperty(SDL_GetSurfaceProperties(convert), "sdl2-compat.surface2");
    }

    // We're ready to go!
    return convert;

error:
    if (temp_palette) {
        SDL_DestroyPalette(temp_palette);
    }
    if (convert) {
        SDL_DestroySurface(convert);
    }
    return NULL;
}

SDL_Surface *SDL_ConvertSurfaceAndColorspace(SDL_Surface *surface, SDL_PixelFormat format, SDL_Palette *palette, SDL_Colorspace colorspace, SDL_PropertiesID props)
{
    return SDL_ConvertSurfaceRectAndColorspace(surface, NULL, format, palette, colorspace, props);
}

SDL_Surface *SDL_RotateSurface(SDL_Surface *surface, float angle)
{
    SDL_Surface *rotated = NULL;

    CHECK_PARAM(!SDL_SurfaceValid(surface)) {
        SDL_InvalidParamError("surface");
        return NULL;
    }

    SDL_Rect rect_dest;
    double cangle, sangle;
    SDL_FPoint center = { surface->w * 0.5f, surface->h * 0.5f };
    SDLgfx_rotozoomSurfaceSizeTrig(surface->w, surface->h, angle, &center, &rect_dest, &cangle, &sangle);

    // This function requires a 32-bit surface or 8-bit surface with a colorkey
    if ((SDL_BITSPERPIXEL(surface->format) == 32 && SDL_PIXELLAYOUT(surface->format) == SDL_PACKEDLAYOUT_8888) ||
        (surface->format == SDL_PIXELFORMAT_INDEX8 && SDL_SurfaceHasColorKey(surface))) {
        rotated = SDLgfx_rotateSurface(surface, angle, 1, 0, 0, &rect_dest, cangle, sangle, &center);
    } else {
        SDL_Surface *convert = SDL_ConvertSurface(surface, SDL_PIXELFORMAT_RGBA32);
        if (convert) {
            SDL_Surface *tmp = SDLgfx_rotateSurface(convert, angle, 1, 0, 0, &rect_dest, cangle, sangle, &center);
            if (tmp) {
                rotated = SDL_ConvertSurfaceAndColorspace(tmp, surface->format, SI(surface)->palette, SI(surface)->colorspace, SI(surface)->props);
                SDL_DestroySurface(tmp);
            }
            SDL_DestroySurface(convert);
        }
    }

    if (rotated) {
        if (SDL_HasProperty(SI(surface)->props, SDL_PROP_SURFACE_ROTATION_FLOAT)) {
            const float rotation = (SDL_GetNumberProperty(SI(surface)->props, SDL_PROP_SURFACE_ROTATION_FLOAT, 0) - angle);
            SDL_SetFloatProperty(SDL_GetSurfaceProperties(rotated), SDL_PROP_SURFACE_ROTATION_FLOAT, rotation);
        }
    }

    return rotated;
}

SDL_Surface *SDL_DuplicateSurface(SDL_Surface *surface)
{
    CHECK_PARAM(!SDL_SurfaceValid(surface)) {
        SDL_InvalidParamError("surface");
        return NULL;
    }

    return SDL_ConvertSurfaceAndColorspace(surface, surface->format, SI(surface)->palette, SI(surface)->colorspace, SI(surface)->props);
}

SDL_Surface *SDL_ScaleSurface(SDL_Surface *surface, int width, int height, SDL_ScaleMode scaleMode)
{
    SDL_Surface *convert = NULL;
    Uint32 copy_flags;
    SDL_Color copy_color;
    bool rc;

    CHECK_PARAM(!SDL_SurfaceValid(surface)) {
        SDL_InvalidParamError("surface");
        goto error;
    }


    if (SDL_ISPIXELFORMAT_INDEXED(surface->format)) {
        // Linear scaling requires conversion to RGBA and then slow pixel color lookup
        scaleMode = SDL_SCALEMODE_NEAREST;
    }

    // Create a new surface with the desired size
    if (surface->pixels || SDL_MUSTLOCK(surface)) {
        convert = SDL_CreateSurface(width, height, surface->format);
    } else {
        convert = SDL_CreateSurfaceFrom(width, height, surface->format, NULL, 0);
    }
    if (!convert) {
        goto error;
    }
    SDL_SetSurfacePalette(convert, SI(surface)->palette);
    SDL_SetSurfaceColorspace(convert, SI(surface)->colorspace);
    SDL_SetSurfaceRLE(convert, SDL_SurfaceHasRLE(surface));

    if (surface->pixels || SDL_MUSTLOCK(surface)) {
        // Save the original copy flags
        copy_flags = SI(surface)->map.info.flags;
        copy_color.r = SI(surface)->map.info.r;
        copy_color.g = SI(surface)->map.info.g;
        copy_color.b = SI(surface)->map.info.b;
        copy_color.a = SI(surface)->map.info.a;
        SI(surface)->map.info.r = 0xFF;
        SI(surface)->map.info.g = 0xFF;
        SI(surface)->map.info.b = 0xFF;
        SI(surface)->map.info.a = 0xFF;
        SI(surface)->map.info.flags = (copy_flags & (SDL_COPY_RLE_COLORKEY | SDL_COPY_RLE_ALPHAKEY));
        SDL_InvalidateMap(&SI(surface)->map);

        rc = SDL_BlitSurfaceScaled(surface, NULL, convert, NULL, scaleMode);

        // Clean up the original surface, and update converted surface
        SI(convert)->map.info.r = copy_color.r;
        SI(convert)->map.info.g = copy_color.g;
        SI(convert)->map.info.b = copy_color.b;
        SI(convert)->map.info.a = copy_color.a;
        SI(convert)->map.info.flags = (copy_flags & ~(SDL_COPY_RLE_COLORKEY | SDL_COPY_RLE_ALPHAKEY));
        SI(surface)->map.info.r = copy_color.r;
        SI(surface)->map.info.g = copy_color.g;
        SI(surface)->map.info.b = copy_color.b;
        SI(surface)->map.info.a = copy_color.a;
        SI(surface)->map.info.flags = copy_flags;
        SDL_InvalidateMap(&SI(surface)->map);
    } else {
        rc = true;
    }

    // SDL_BlitSurfaceScaled failed, and so the conversion
    if (!rc) {
        goto error;
    }

    // We're ready to go!
    return convert;

error:
    if (convert) {
        SDL_DestroySurface(convert);
    }
    return NULL;
}

SDL_Surface *SDLOP_ConvertSurfaceRect(SDL_Surface *surface, const SDL_Rect *rect, SDL_PixelFormat format)
{
    CHECK_PARAM(!SDL_SurfaceValid(surface)) {
        SDL_InvalidParamError("surface");
        return NULL;
    }

    return SDL_ConvertSurfaceRectAndColorspace(surface, rect, format, NULL, SDLOP_GetDefaultColorspaceForFormat(format), SI(surface)->props);
}

SDL_Surface *SDL_ConvertSurface(SDL_Surface *surface, SDL_PixelFormat format)
{
    return SDLOP_ConvertSurfaceRect(surface, NULL, format);
}


bool SDL_ConvertPixelsAndColorspace(int width, int height,
                      SDL_PixelFormat src_format, SDL_Colorspace src_colorspace, SDL_PropertiesID src_properties, const void *src, int src_pitch,
                      SDL_PixelFormat dst_format, SDL_Colorspace dst_colorspace, SDL_PropertiesID dst_properties, void *dst, int dst_pitch)
{
    SDLOP_SurfaceData src_surface;
    SDLOP_SurfaceData dst_surface;
    SDL_Rect rect;
    void *nonconst_src = (void *)src;
    bool result;

    CHECK_PARAM(!src) {
        return SDL_InvalidParamError("src");
    }
    CHECK_PARAM(!src_pitch) {
        return SDL_InvalidParamError("src_pitch");
    }
    CHECK_PARAM(!dst) {
        return SDL_InvalidParamError("dst");
    }
    CHECK_PARAM(!dst_pitch) {
        return SDL_InvalidParamError("dst_pitch");
    }
    CHECK_PARAM(width < 0) {
        return SDL_InvalidParamError("width");
    }
    CHECK_PARAM(height < 0) {
        return SDL_InvalidParamError("height");
    }

    if (src_colorspace == SDL_COLORSPACE_UNKNOWN) {
        src_colorspace = SDLOP_GetDefaultColorspaceForFormat(src_format);
    }
    if (dst_colorspace == SDL_COLORSPACE_UNKNOWN) {
        dst_colorspace = SDLOP_GetDefaultColorspaceForFormat(dst_format);
    }

    if (SDL_ISPIXELFORMAT_FOURCC(src_format) || SDL_ISPIXELFORMAT_FOURCC(dst_format)) {
        return SDL_SetError("SDLop does not support FOURCC (YUV) pixel conversion");
    }

    // Fast path for same format copy
    if (src_format == dst_format && src_colorspace == dst_colorspace) {
        if (src_pitch == dst_pitch) {
            SDL_memcpy(dst, src, (size_t)height * (size_t)src_pitch);
        } else {
            int i;
            const int bpp = SDL_BYTESPERPIXEL(src_format);
            width *= bpp;
            for (i = height; i--;) {
                SDL_memcpy(dst, src, width);
                src = (const Uint8 *)src + src_pitch;
                dst = (Uint8 *)dst + dst_pitch;
            }
        }
        return true;
    }

    if (!SDLOP_InitializeSurface(&src_surface.pub, width, height, src_format, src_colorspace, src_properties, nonconst_src, src_pitch, true)) {
        return false;
    }
    SDL_SetSurfaceBlendMode(&src_surface.pub, SDL_BLENDMODE_NONE);

    if (!SDLOP_InitializeSurface(&dst_surface.pub, width, height, dst_format, dst_colorspace, dst_properties, dst, dst_pitch, true)) {
        return false;
    }

    // Set up the rect and go!
    rect.x = 0;
    rect.y = 0;
    rect.w = width;
    rect.h = height;
    result = SDL_BlitSurfaceUnchecked(&src_surface.pub, &rect, &dst_surface.pub, &rect);

    SDL_DestroySurface(&src_surface.pub);
    SDL_DestroySurface(&dst_surface.pub);

    return result;
}
