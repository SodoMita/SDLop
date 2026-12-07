/*
  SDLop - web (WebAssembly) WebGPU host interface.

  Contract between src/video/web/sdlop_webgpu.c and web/webgpu.mjs (provided as
  the wasm import module "wgpu" by web/sdlop.mjs). No Emscripten is involved:
  every call routes directly to the browser's navigator.gpu objects.

  Hot-path commands (draw, dispatch, bind, copy, writeBuffer, getters) pass raw
  scalars across the wasm boundary with zero allocation. Complex nested
  descriptors (pipeline, bind group, render pass, device, texture, sampler,
  surface configuration) are encoded into a deterministic, alignment-free
  little-endian byte stream so C struct layout and padding never cross the ABI.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#ifndef sdlop_webgpu_host_h_
#define sdlop_webgpu_host_h_

#include "internal/sdlop_internal.h"

#if SDLOP_WEB

#include <stdint.h>

#define SDLOP_WGPU_IMPORT(name) __attribute__((import_module("wgpu"), import_name(#name)))
#define SDLOP_WGPU_EXPORT(name) __attribute__((export_name(#name)))

/* ---------- availability / GPU singleton ---------- */

extern int wgpu_available(void) SDLOP_WGPU_IMPORT(wgpu_available);
extern int wgpu_has_jspi(void) SDLOP_WGPU_IMPORT(wgpu_has_jspi);
extern uint32_t wgpu_get_preferred_canvas_format(void) SDLOP_WGPU_IMPORT(wgpu_get_preferred_canvas_format);
extern int wgpu_has_wgsl_language_feature(uint32_t feature) SDLOP_WGPU_IMPORT(wgpu_has_wgsl_language_feature);
extern void wgpu_get_wgsl_language_features(uint32_t *out_ptr, uint32_t *out_len) SDLOP_WGPU_IMPORT(wgpu_get_wgsl_language_features);

/* ---------- generic handles & labels ---------- */

extern void wgpu_release(uint32_t id) SDLOP_WGPU_IMPORT(wgpu_release);
extern void wgpu_set_label(uint32_t id, const char *ptr, uint32_t len) SDLOP_WGPU_IMPORT(wgpu_set_label);

/* ---------- external JS image/video sources ---------- */

extern uint32_t wgpu_ext_from_canvas_handle(int32_t canvas_handle) SDLOP_WGPU_IMPORT(wgpu_ext_from_canvas_handle);
extern uint32_t wgpu_ext_query_selector(const char *ptr, uint32_t len) SDLOP_WGPU_IMPORT(wgpu_ext_query_selector);
extern void wgpu_ext_release(uint32_t ext_id) SDLOP_WGPU_IMPORT(wgpu_ext_release);

/* ---------- futures & JSPI timed wait ---------- */

/* Wrapped in WebAssembly.Suspending by web/sdlop.mjs when JSPI is enabled.
 * Only call when sdlop_host_can_suspend() returns 1. */
extern void wgpu_wait_any_suspend(const uint64_t *future_ids, uint32_t count, uint64_t timeout_ns) SDLOP_WGPU_IMPORT(wgpu_wait_any_suspend);
extern void wgpu_drop_future(uint64_t future_id) SDLOP_WGPU_IMPORT(wgpu_drop_future);

/* ---------- instance / surface ---------- */

extern void wgpu_request_adapter(uint64_t future_id, const uint8_t *desc, uint32_t len) SDLOP_WGPU_IMPORT(wgpu_request_adapter);
extern uint32_t wgpu_surface_create_from_canvas_handle(int32_t canvas_handle) SDLOP_WGPU_IMPORT(wgpu_surface_create_from_canvas_handle);
extern uint32_t wgpu_surface_create_from_selector(const char *ptr, uint32_t len) SDLOP_WGPU_IMPORT(wgpu_surface_create_from_selector);
extern void wgpu_surface_configure(uint32_t surface, const uint8_t *desc, uint32_t len) SDLOP_WGPU_IMPORT(wgpu_surface_configure);
extern void wgpu_surface_unconfigure(uint32_t surface) SDLOP_WGPU_IMPORT(wgpu_surface_unconfigure);
extern uint32_t wgpu_surface_get_current_texture(uint32_t surface, uint32_t *out_status) SDLOP_WGPU_IMPORT(wgpu_surface_get_current_texture);
extern int wgpu_surface_get_configuration(uint32_t surface, uint32_t *out_ptr, uint32_t *out_len) SDLOP_WGPU_IMPORT(wgpu_surface_get_configuration);

/* ---------- adapter ---------- */

extern int wgpu_adapter_get_limits(uint32_t adapter, uint32_t *out_ptr, uint32_t *out_len) SDLOP_WGPU_IMPORT(wgpu_adapter_get_limits);
extern int wgpu_adapter_has_feature(uint32_t adapter, uint32_t feature) SDLOP_WGPU_IMPORT(wgpu_adapter_has_feature);
extern void wgpu_adapter_get_features(uint32_t adapter, uint32_t *out_ptr, uint32_t *out_len) SDLOP_WGPU_IMPORT(wgpu_adapter_get_features);
extern int wgpu_adapter_get_info(uint32_t adapter, uint32_t *out_ptr, uint32_t *out_len) SDLOP_WGPU_IMPORT(wgpu_adapter_get_info);
extern void wgpu_adapter_request_device(uint32_t adapter, uint64_t req_future_id, uint64_t lost_future_id, int has_uncaptured_cb, const uint8_t *desc, uint32_t len) SDLOP_WGPU_IMPORT(wgpu_adapter_request_device);

/* ---------- device ---------- */

extern int wgpu_device_get_limits(uint32_t device, uint32_t *out_ptr, uint32_t *out_len) SDLOP_WGPU_IMPORT(wgpu_device_get_limits);
extern int wgpu_device_has_feature(uint32_t device, uint32_t feature) SDLOP_WGPU_IMPORT(wgpu_device_has_feature);
extern void wgpu_device_get_features(uint32_t device, uint32_t *out_ptr, uint32_t *out_len) SDLOP_WGPU_IMPORT(wgpu_device_get_features);
extern int wgpu_device_get_adapter_info(uint32_t device, uint32_t *out_ptr, uint32_t *out_len) SDLOP_WGPU_IMPORT(wgpu_device_get_adapter_info);
extern uint32_t wgpu_device_get_queue(uint32_t device) SDLOP_WGPU_IMPORT(wgpu_device_get_queue);
extern void wgpu_device_destroy(uint32_t device) SDLOP_WGPU_IMPORT(wgpu_device_destroy);
extern void wgpu_device_push_error_scope(uint32_t device, uint32_t filter) SDLOP_WGPU_IMPORT(wgpu_device_push_error_scope);
extern void wgpu_device_pop_error_scope(uint32_t device, uint64_t future_id) SDLOP_WGPU_IMPORT(wgpu_device_pop_error_scope);
extern uint32_t wgpu_device_create_buffer(uint32_t device, const uint8_t *desc, uint32_t len) SDLOP_WGPU_IMPORT(wgpu_device_create_buffer);
extern uint32_t wgpu_device_create_texture(uint32_t device, const uint8_t *desc, uint32_t len) SDLOP_WGPU_IMPORT(wgpu_device_create_texture);
extern uint32_t wgpu_device_create_sampler(uint32_t device, const uint8_t *desc, uint32_t len) SDLOP_WGPU_IMPORT(wgpu_device_create_sampler);
extern uint32_t wgpu_device_create_bind_group_layout(uint32_t device, const uint8_t *desc, uint32_t len) SDLOP_WGPU_IMPORT(wgpu_device_create_bind_group_layout);
extern uint32_t wgpu_device_create_bind_group(uint32_t device, const uint8_t *desc, uint32_t len) SDLOP_WGPU_IMPORT(wgpu_device_create_bind_group);
extern uint32_t wgpu_device_create_pipeline_layout(uint32_t device, const uint8_t *desc, uint32_t len) SDLOP_WGPU_IMPORT(wgpu_device_create_pipeline_layout);
extern uint32_t wgpu_device_create_shader_module(uint32_t device, const uint8_t *desc, uint32_t len) SDLOP_WGPU_IMPORT(wgpu_device_create_shader_module);
extern uint32_t wgpu_device_create_compute_pipeline(uint32_t device, const uint8_t *desc, uint32_t len) SDLOP_WGPU_IMPORT(wgpu_device_create_compute_pipeline);
extern void wgpu_device_create_compute_pipeline_async(uint32_t device, uint64_t future_id, const uint8_t *desc, uint32_t len) SDLOP_WGPU_IMPORT(wgpu_device_create_compute_pipeline_async);
extern uint32_t wgpu_device_create_render_pipeline(uint32_t device, const uint8_t *desc, uint32_t len) SDLOP_WGPU_IMPORT(wgpu_device_create_render_pipeline);
extern void wgpu_device_create_render_pipeline_async(uint32_t device, uint64_t future_id, const uint8_t *desc, uint32_t len) SDLOP_WGPU_IMPORT(wgpu_device_create_render_pipeline_async);
extern uint32_t wgpu_device_create_command_encoder(uint32_t device, const char *label_ptr, uint32_t label_len) SDLOP_WGPU_IMPORT(wgpu_device_create_command_encoder);
extern uint32_t wgpu_device_create_render_bundle_encoder(uint32_t device, const uint8_t *desc, uint32_t len) SDLOP_WGPU_IMPORT(wgpu_device_create_render_bundle_encoder);
extern uint32_t wgpu_device_create_query_set(uint32_t device, const char *label_ptr, uint32_t label_len, uint32_t type, uint32_t count) SDLOP_WGPU_IMPORT(wgpu_device_create_query_set);
extern uint32_t wgpu_device_import_external_texture(uint32_t device, const char *label_ptr, uint32_t label_len, uint32_t source_ext_id, uint32_t color_space) SDLOP_WGPU_IMPORT(wgpu_device_import_external_texture);

/* ---------- buffer ---------- */

extern void wgpu_buffer_map_async(uint32_t buffer, uint64_t future_id, uint32_t mode, uint64_t offset, uint64_t size) SDLOP_WGPU_IMPORT(wgpu_buffer_map_async);
extern uint32_t wgpu_buffer_get_mapped_range(uint32_t buffer, uint64_t offset, uint64_t size, uint8_t *dst_ptr) SDLOP_WGPU_IMPORT(wgpu_buffer_get_mapped_range);
extern void wgpu_buffer_flush_mapped_range(uint32_t range_id, const uint8_t *src_ptr, uint32_t size) SDLOP_WGPU_IMPORT(wgpu_buffer_flush_mapped_range);
extern void wgpu_buffer_drop_mapped_range(uint32_t range_id) SDLOP_WGPU_IMPORT(wgpu_buffer_drop_mapped_range);
extern int wgpu_buffer_read_mapped_range(uint32_t buffer, uint64_t offset, uint8_t *dst_ptr, uint32_t size) SDLOP_WGPU_IMPORT(wgpu_buffer_read_mapped_range);
extern int wgpu_buffer_write_mapped_range(uint32_t buffer, uint64_t offset, const uint8_t *src_ptr, uint32_t size) SDLOP_WGPU_IMPORT(wgpu_buffer_write_mapped_range);
extern void wgpu_buffer_unmap(uint32_t buffer) SDLOP_WGPU_IMPORT(wgpu_buffer_unmap);
extern void wgpu_buffer_destroy(uint32_t buffer) SDLOP_WGPU_IMPORT(wgpu_buffer_destroy);
extern uint64_t wgpu_buffer_get_size(uint32_t buffer) SDLOP_WGPU_IMPORT(wgpu_buffer_get_size);
extern uint32_t wgpu_buffer_get_usage(uint32_t buffer) SDLOP_WGPU_IMPORT(wgpu_buffer_get_usage);
extern uint32_t wgpu_buffer_get_map_state(uint32_t buffer) SDLOP_WGPU_IMPORT(wgpu_buffer_get_map_state);

/* ---------- texture ---------- */

extern uint32_t wgpu_texture_create_view(uint32_t texture, const uint8_t *desc, uint32_t len) SDLOP_WGPU_IMPORT(wgpu_texture_create_view);
extern void wgpu_texture_destroy(uint32_t texture) SDLOP_WGPU_IMPORT(wgpu_texture_destroy);
extern uint32_t wgpu_texture_get_width(uint32_t texture) SDLOP_WGPU_IMPORT(wgpu_texture_get_width);
extern uint32_t wgpu_texture_get_height(uint32_t texture) SDLOP_WGPU_IMPORT(wgpu_texture_get_height);
extern uint32_t wgpu_texture_get_depth_or_array_layers(uint32_t texture) SDLOP_WGPU_IMPORT(wgpu_texture_get_depth_or_array_layers);
extern uint32_t wgpu_texture_get_mip_level_count(uint32_t texture) SDLOP_WGPU_IMPORT(wgpu_texture_get_mip_level_count);
extern uint32_t wgpu_texture_get_sample_count(uint32_t texture) SDLOP_WGPU_IMPORT(wgpu_texture_get_sample_count);
extern uint32_t wgpu_texture_get_dimension(uint32_t texture) SDLOP_WGPU_IMPORT(wgpu_texture_get_dimension);
extern uint32_t wgpu_texture_get_texture_binding_view_dimension(uint32_t texture) SDLOP_WGPU_IMPORT(wgpu_texture_get_texture_binding_view_dimension);
extern uint32_t wgpu_texture_get_format(uint32_t texture) SDLOP_WGPU_IMPORT(wgpu_texture_get_format);
extern uint32_t wgpu_texture_get_usage(uint32_t texture) SDLOP_WGPU_IMPORT(wgpu_texture_get_usage);

/* ---------- shader module / pipeline / query set ---------- */

extern void wgpu_shader_module_get_compilation_info(uint32_t shader, uint64_t future_id) SDLOP_WGPU_IMPORT(wgpu_shader_module_get_compilation_info);
extern uint32_t wgpu_pipeline_get_bind_group_layout(uint32_t pipeline, uint32_t group_index) SDLOP_WGPU_IMPORT(wgpu_pipeline_get_bind_group_layout);
extern void wgpu_query_set_destroy(uint32_t qs) SDLOP_WGPU_IMPORT(wgpu_query_set_destroy);
extern uint32_t wgpu_query_set_get_type(uint32_t qs) SDLOP_WGPU_IMPORT(wgpu_query_set_get_type);
extern uint32_t wgpu_query_set_get_count(uint32_t qs) SDLOP_WGPU_IMPORT(wgpu_query_set_get_count);

/* ---------- queue ---------- */

extern void wgpu_queue_submit(uint32_t queue, const uint32_t *cmd_ids, uint32_t count) SDLOP_WGPU_IMPORT(wgpu_queue_submit);
extern void wgpu_queue_on_submitted_work_done(uint32_t queue, uint64_t future_id) SDLOP_WGPU_IMPORT(wgpu_queue_on_submitted_work_done);
extern void wgpu_queue_write_buffer(uint32_t queue, uint32_t buffer, uint64_t buffer_offset, const uint8_t *data, uint32_t size) SDLOP_WGPU_IMPORT(wgpu_queue_write_buffer);
extern void wgpu_queue_write_texture(uint32_t queue, uint32_t texture, uint32_t mip, uint32_t ox, uint32_t oy, uint32_t oz, uint32_t aspect, const uint8_t *data, uint32_t data_size, uint64_t data_offset, uint32_t bytes_per_row, uint32_t rows_per_image, uint32_t w, uint32_t h, uint32_t d) SDLOP_WGPU_IMPORT(wgpu_queue_write_texture);
extern void wgpu_queue_copy_external_image_to_texture(uint32_t queue, uint32_t src_ext_id, uint32_t sx, uint32_t sy, int flip_y, uint32_t dst_tex, uint32_t mip, uint32_t dx, uint32_t dy, uint32_t dz, uint32_t aspect, uint32_t color_space, int premul_alpha, uint32_t w, uint32_t h, uint32_t d) SDLOP_WGPU_IMPORT(wgpu_queue_copy_external_image_to_texture);

/* ---------- command encoder ---------- */

extern uint32_t wgpu_cmd_enc_finish(uint32_t enc, const char *label_ptr, uint32_t label_len) SDLOP_WGPU_IMPORT(wgpu_cmd_enc_finish);
extern uint32_t wgpu_cmd_enc_begin_compute_pass(uint32_t enc, const char *label_ptr, uint32_t label_len, uint32_t ts_qs, uint32_t ts_begin, uint32_t ts_end) SDLOP_WGPU_IMPORT(wgpu_cmd_enc_begin_compute_pass);
extern uint32_t wgpu_cmd_enc_begin_render_pass(uint32_t enc, const uint8_t *desc, uint32_t len) SDLOP_WGPU_IMPORT(wgpu_cmd_enc_begin_render_pass);
extern void wgpu_cmd_enc_copy_buffer_to_buffer(uint32_t enc, uint32_t src, uint64_t src_off, uint32_t dst, uint64_t dst_off, uint64_t size) SDLOP_WGPU_IMPORT(wgpu_cmd_enc_copy_buffer_to_buffer);
extern void wgpu_cmd_enc_copy_buffer_to_texture(uint32_t enc, uint32_t src_buf, uint64_t offset, uint32_t bpr, uint32_t rpi, uint32_t dst_tex, uint32_t mip, uint32_t ox, uint32_t oy, uint32_t oz, uint32_t aspect, uint32_t w, uint32_t h, uint32_t d) SDLOP_WGPU_IMPORT(wgpu_cmd_enc_copy_buffer_to_texture);
extern void wgpu_cmd_enc_copy_texture_to_buffer(uint32_t enc, uint32_t src_tex, uint32_t mip, uint32_t ox, uint32_t oy, uint32_t oz, uint32_t aspect, uint32_t dst_buf, uint64_t offset, uint32_t bpr, uint32_t rpi, uint32_t w, uint32_t h, uint32_t d) SDLOP_WGPU_IMPORT(wgpu_cmd_enc_copy_texture_to_buffer);
extern void wgpu_cmd_enc_copy_texture_to_texture(uint32_t enc, uint32_t src_tex, uint32_t smip, uint32_t sox, uint32_t soy, uint32_t soz, uint32_t saspect, uint32_t dst_tex, uint32_t dmip, uint32_t dox, uint32_t doy, uint32_t doz, uint32_t daspect, uint32_t w, uint32_t h, uint32_t d) SDLOP_WGPU_IMPORT(wgpu_cmd_enc_copy_texture_to_texture);
extern void wgpu_cmd_enc_clear_buffer(uint32_t enc, uint32_t buffer, uint64_t offset, uint64_t size) SDLOP_WGPU_IMPORT(wgpu_cmd_enc_clear_buffer);
extern void wgpu_cmd_enc_resolve_query_set(uint32_t enc, uint32_t qs, uint32_t first, uint32_t count, uint32_t dst, uint64_t dst_off) SDLOP_WGPU_IMPORT(wgpu_cmd_enc_resolve_query_set);
extern void wgpu_cmd_enc_write_timestamp(uint32_t enc, uint32_t qs, uint32_t query_index) SDLOP_WGPU_IMPORT(wgpu_cmd_enc_write_timestamp);

/* ---------- shared debug / binding / pass mixins ---------- */

extern void wgpu_push_debug_group(uint32_t id, const char *ptr, uint32_t len) SDLOP_WGPU_IMPORT(wgpu_push_debug_group);
extern void wgpu_pop_debug_group(uint32_t id) SDLOP_WGPU_IMPORT(wgpu_pop_debug_group);
extern void wgpu_insert_debug_marker(uint32_t id, const char *ptr, uint32_t len) SDLOP_WGPU_IMPORT(wgpu_insert_debug_marker);
extern void wgpu_pass_set_pipeline(uint32_t pass, uint32_t pipeline) SDLOP_WGPU_IMPORT(wgpu_pass_set_pipeline);
extern void wgpu_pass_set_bind_group(uint32_t pass, uint32_t group_index, uint32_t group, const uint32_t *dyn_offsets, uint32_t dyn_count) SDLOP_WGPU_IMPORT(wgpu_pass_set_bind_group);
extern void wgpu_pass_set_immediates(uint32_t pass, uint32_t offset, const uint8_t *data, uint32_t size) SDLOP_WGPU_IMPORT(wgpu_pass_set_immediates);
extern void wgpu_pass_end(uint32_t pass) SDLOP_WGPU_IMPORT(wgpu_pass_end);

/* ---------- compute pass ---------- */

extern void wgpu_compute_dispatch(uint32_t pass, uint32_t x, uint32_t y, uint32_t z) SDLOP_WGPU_IMPORT(wgpu_compute_dispatch);
extern void wgpu_compute_dispatch_indirect(uint32_t pass, uint32_t buf, uint64_t off) SDLOP_WGPU_IMPORT(wgpu_compute_dispatch_indirect);

/* ---------- render pass & render bundle mixins ---------- */

extern void wgpu_render_set_vertex_buffer(uint32_t enc, uint32_t slot, uint32_t buf, uint64_t off, uint64_t size) SDLOP_WGPU_IMPORT(wgpu_render_set_vertex_buffer);
extern void wgpu_render_set_index_buffer(uint32_t enc, uint32_t buf, uint32_t format, uint64_t off, uint64_t size) SDLOP_WGPU_IMPORT(wgpu_render_set_index_buffer);
extern void wgpu_render_draw(uint32_t enc, uint32_t vtx_cnt, uint32_t inst_cnt, uint32_t first_vtx, uint32_t first_inst) SDLOP_WGPU_IMPORT(wgpu_render_draw);
extern void wgpu_render_draw_indexed(uint32_t enc, uint32_t idx_cnt, uint32_t inst_cnt, uint32_t first_idx, int32_t base_vtx, uint32_t first_inst) SDLOP_WGPU_IMPORT(wgpu_render_draw_indexed);
extern void wgpu_render_draw_indirect(uint32_t enc, uint32_t buf, uint64_t off) SDLOP_WGPU_IMPORT(wgpu_render_draw_indirect);
extern void wgpu_render_draw_indexed_indirect(uint32_t enc, uint32_t buf, uint64_t off) SDLOP_WGPU_IMPORT(wgpu_render_draw_indexed_indirect);

/* ---------- render pass ---------- */

extern void wgpu_render_pass_execute_bundles(uint32_t pass, const uint32_t *bundle_ids, uint32_t count) SDLOP_WGPU_IMPORT(wgpu_render_pass_execute_bundles);
extern void wgpu_render_pass_set_stencil_reference(uint32_t pass, uint32_t ref) SDLOP_WGPU_IMPORT(wgpu_render_pass_set_stencil_reference);
extern void wgpu_render_pass_set_blend_constant(uint32_t pass, double r, double g, double b, double a) SDLOP_WGPU_IMPORT(wgpu_render_pass_set_blend_constant);
extern void wgpu_render_pass_set_viewport(uint32_t pass, float x, float y, float w, float h, float min_d, float max_d) SDLOP_WGPU_IMPORT(wgpu_render_pass_set_viewport);
extern void wgpu_render_pass_set_scissor_rect(uint32_t pass, uint32_t x, uint32_t y, uint32_t w, uint32_t h) SDLOP_WGPU_IMPORT(wgpu_render_pass_set_scissor_rect);
extern void wgpu_render_pass_begin_occlusion_query(uint32_t pass, uint32_t query_index) SDLOP_WGPU_IMPORT(wgpu_render_pass_begin_occlusion_query);
extern void wgpu_render_pass_end_occlusion_query(uint32_t pass) SDLOP_WGPU_IMPORT(wgpu_render_pass_end_occlusion_query);

/* ---------- render bundle encoder ---------- */

extern uint32_t wgpu_render_bundle_enc_finish(uint32_t enc, const char *label_ptr, uint32_t label_len) SDLOP_WGPU_IMPORT(wgpu_render_bundle_enc_finish);

/* ---------- exports called back by web/webgpu.mjs ---------- */

SDLOP_WGPU_EXPORT(sdlop_webgpu_alloc)
void *SDLOP_WebGPUAlloc(uint32_t size);

SDLOP_WGPU_EXPORT(sdlop_webgpu_on_future_obj)
void SDLOP_WebGPUOnFutureObj(uint64_t future_id, uint32_t status, uint32_t obj_id, const char *msg_ptr, uint32_t msg_len);

SDLOP_WGPU_EXPORT(sdlop_webgpu_on_pop_error_scope)
void SDLOP_WebGPUOnPopErrorScope(uint64_t future_id, uint32_t status, uint32_t err_type, const char *msg_ptr, uint32_t msg_len);

SDLOP_WGPU_EXPORT(sdlop_webgpu_on_compilation_info)
void SDLOP_WebGPUOnCompilationInfo(uint64_t future_id, uint32_t status, const uint8_t *data_ptr, uint32_t data_len);

SDLOP_WGPU_EXPORT(sdlop_webgpu_on_uncaptured_error)
void SDLOP_WebGPUOnUncapturedError(uint32_t device_id, uint32_t err_type, const char *msg_ptr, uint32_t msg_len);

#endif /* SDLOP_WEB */

#endif /* sdlop_webgpu_host_h_ */
