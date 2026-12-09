# Enum decoding audit — pre-merge record

Scope: every place in `web/webgpu.mjs` that turns a C-side enum code into a
JavaScript descriptor value. The question asked of each site was:

> If this code is not a member of the enum, what does the bridge do?

The bug class behind four separate review rounds is that `enumStr()` returns
`undefined` for **two different things** — an enum's documented zero member
(`WGPU*_Undefined`) and a code that appears nowhere in the enum. A decoder
written as `if (x !== undefined) desc.field = x` cannot tell them apart, so
garbage becomes "the caller left it unset" and the device substitutes its own
default. The pass or object then either runs with different behaviour than the
caller wrote, or fails somewhere else with an error that names a JS member
rather than the C enum that caused it.

## Method

1. Enumerated every `enumStr()` call site: **75**.
2. Classified each enum table by whether it contains a zero member, since only
   those tables can produce the ambiguity at all (29 of 54 tables do).
3. For every site, determined the correct policy:
   * **required** — the device rejects the object with the field absent, so an
     undecodable code must refuse the `create()` and say why;
   * **optional** — the field has a documented default, so `_Undefined` keeps
     its meaning and only an *unrecognised* code is reported;
   * **tri-state** — `WGPULoadOp`/`WGPUStoreOp`/`WGPUOptionalBool`, where both
     the zero and the unknown cases are meaningful and must be separated.
4. Rewrote every site against a shared helper, so the policy is visible at the
   call site rather than implied by an `!== undefined` check.

## Result

| Policy | Helper | Sites |
|---|---|---|
| Refuse the `create()`, report the field | `requiredEnum(ctx, table, code, what)` | 16 |
| Decode or report, never guess | `optionalEnum(table, code)` | 37 |
| Separate `_Undefined` from unknown | `enumCodec(table, code)` | 7 |
| Genuinely fine as-is (documented) | `enumStr()` | 14 |

The 14 remaining raw `enumStr()` calls are: feature-query predicates three times
(answering "no" for a feature that does not exist is honest), the surface's
`requestedFormat` (which now reports an unrecognised code separately), and the
documentation comments that describe the ambiguity itself.

### Fields that now refuse the descriptor

`texture_format` (texture, render pipeline depth-stencil, fragment target,
storage-texture binding, view formatter), `vertex_format`, `address_mode` ×3,
`filter_mode` ×2, `mipmap_filter_mode`, `query_type`.

### Reported rather than applied

`predefined_color_space`, `tone_mapping_mode`, `texture_aspect`, swizzle
components, `index_format` on `setIndexBuffer` (which throws rather than raising
a validation error), `error_filter` on `pushErrorScope` (a dropped push makes the
matching `pop` observe the wrong scope), and unknown `feature_name` entries in
`requestDevice`.

## Verification

`tests/test_web_webgpu_enums.c` drives one descriptor field per case with a code
past the end of its enum, and asserts:

* each required field **refuses** the `create()`;
* two **controls** still succeed — an unmodified valid pipeline, and a pipeline
  whose enum fields are all left at `_Undefined`. Without these, every "refused"
  could be a descriptor that was broken for an unrelated reason.

`--require-log` in CMake holds the other half: the bridge itself must say which
field and which enum, because a refusal-causing error thrown by the device
looks identical to a refusal the bridge decided on.

### Two findings from building this test

**The test was initially passing for the wrong reason.** The first version used
`0x63` (99) as the "invalid" code everywhere. 99 is a valid `WGPUTextureFormat`
(`astc-12x10-unorm-srgb`), so the three texture cases were being refused by the
device for lacking the `texture-compression-astc` feature — nothing to do with
the enum. Each table now has its own constant above that table's maximum. The
same trap is waiting for anyone who assumes "a big number" is an invalid enum
value.

**Six of the nine "refused" verdicts were the device throwing, not the bridge
deciding.** With `requiredEnum()` reverted to the old `!== undefined` shape, the
C test still reported only four failures — the texture-format cases still
returned `NULL`, because the browser threw a `TypeError` for the missing member.
Only the log assertions revealed that the bridge had stopped explaining itself.
That is the same lesson as the aspect-warning finding: a test that only checks
"did it fail" cannot distinguish a deliberate refusal from an accident.

### Negative controls run

| Reverted fix | Result |
|---|---|
| `requiredEnum()` → `if (x !== undefined)` | controls fail, 4 cases accepted, 6 log assertions fail |
| view aspect check disabled | exactly 1 case accepted, its log assertion fails |

## Not covered

`descriptor.usage` flags, `visibility` masks and the `nextInChain` structures are
bitfields and sType tags rather than enums; they were out of scope for this
audit. `WGPUOptionalBool` is handled, but only `depthWriteEnabled` uses it today.
