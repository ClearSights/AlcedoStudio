# Editor Texture adjustment design

Date: 2026-12-09
Status: T1–T3 implemented and verified with Windows headless tests.
Source audit: `upstream/main` at `4c269f4db520997aae1a8ad6465a9310c955bf91`

## Decisions

- Add a whole-image **Texture** slider directly above **Clarity** in **Post Processing → Detail**.
  Texture works with every display transform, including Film Print.
- Use Lightroom Classic as the visual reference. Give cleaner output priority when matching
  Lightroom would increase halos, noise, or color shifts at equivalent texture strength.
- Rename the current **Texture** section to **Grain and Halation**. Keep its controls and its
  existing Film Print visibility rule.
- Match the interaction and responsiveness of the other Post Processing sliders. Measure Clarity,
  Film Grain, and Halation on the same machine and the same images.
- The separate masking work will cover Texture, Clarity, and Dehaze together. This design adds
  one whole-image value to the DRT/Post owner.

The design uses a signed range of −100 to +100 with a step of 1 and a neutral value of 0.
It specifies a display-referred Vulkan filter with a fixed range of detail sizes. The values
change the strength of the effect. Lightroom slider numbers have no required correspondence.

This plan uses the [Vulkan-only runtime](vulkan_only_backend_plan.md), follows the
[ALDRT display transform](aldrt_display_transform_plan.md), and shares the DRT/Post execution
path described in the [Film Grain plan](film_grain_format_and_stock_plan.md). The
[Native Parameter Access plan](node_mask_editor/phase_nm6p_native_parameter_access_plan.md)
describes the editor write path. Source observations below come from the audited revision.

## Editor behavior

```text
Post Processing
  Detail
    Texture                 0
    Clarity                 …
    Sharpen                 …
  Grain and Halation
    Film Grain              …
    Format                  …
    Halation                …
```

Use the existing `SectionShell`, `EditorAdjustmentValueModel`, and `AdjustmentSlider`. Use
the same row spacing, fill width, scroll handling, theme colors, typography, and narrow-window
behavior as Clarity. The slider and its numeric editor use the accessible name **Texture**.
The model gets its range, precision, and reset value from `EditorParameterCatalog`. Use the
existing signed-percent entry settings for arrow keys, numeric entry, drag, and double-click
reset. Put Texture before Clarity in keyboard navigation. Add the English and Simplified
Chinese translations in the existing catalogs. Use `纹理` for the slider and `颗粒与光晕` for the
section heading, using the existing translation of Halation if it differs.

The control follows the Post panel's enabled state. The slider uses the standard disabled behavior until the active document is ready. Once the document loads, the panel displays the settled
value. Selecting another photo, taking a history step, or changing the displayed version
reloads the value through the existing panel projection. A drag requests interactive frames
and submits one settled transaction if the value changed. A reset submits one settled
transaction. Esc in a numeric editor follows the shared input behavior. The standard render
error message applies to Texture.

Positive Texture increases the contrast of medium-sized detail in hair, fabric, foliage, and
stone. Negative Texture decreases that contrast, such as pores in a portrait. A flat field,
a hard contour, fine detail, and broad shading should change little. A Fit view can show a
weaker effect when the target detail is below the render's sampling resolution. At equal
sampling, pan and zoom must preserve the same effect on the same pixels.

## Current source

Source paths in this section and in the phase descriptions start at `alcedo_studio/src/`
unless they start with `tests/`. Test paths start at `alcedo_studio/`.

| Area | Owner and current behavior |
| --- | --- |
| Editor | `ui/alcedo_main/qml/EditorPostProcessPanel.qml` places Clarity and Sharpen in Detail. The current Texture section contains Film Grain, Format, and Halation. Film Print hides that section and keeps Detail visible. `EditorAdjustmentStack.qml` supplies settled projections. `AdjustmentSlider.qml` and `editor_adjustment_models.cpp` own the shared input behavior. |
| Field access | `app/editor_parameter_catalog.cpp` defines Clarity under `post`. `editor_adjustment_context.cpp` and `editor_pipeline_command_service.cpp` route DRT/Post writes to the DRT. `editor_parameter_write_parse.cpp` and `editor_parameter_write.cpp` parse and apply the scalar. `editor_panel_projection.cpp` reads the model. |
| Model and history | `edit/graph/drt_node_model.cpp` serializes the DRT adjustment array in stored order. `adjustment_ownership.cpp` requires Clarity, Sharpen, Halation, and Film Grain. `edit/history/pipeline_edit_json.cpp` resolves DRT/Post replay targets. `pipeline_document_checkpoint.cpp` computes root identity from the document. `app/document_transfer_planner.cpp` maps DRT/Post types to transfer fields. |
| Render | `edit/runtime/graph_compiler.cpp` compiles the Post array in stored order. `DrtPostExecutor` runs the display transform, then enabled adjustments, alternating two destinations. `DrtPostSchedule` omits Halation and Post Film Grain for Film Print. The Clarity shader applies one Gaussian residual with midtone and edge protection. |
| Color and geometry | `DrtOutputResolver` selects the output encoding, including the export override. `ResolvedRenderGeometry` maps render pixels to full-reference image pixels. `ResolveRenderGeometry` computes the visible patch. Its current sampling footprint expands the source read region and leaves the visible render extent unchanged. |
| Verification | `tests/edit/runtime/vulkan_drt_test.cpp` and `drt_post_executor_test.cpp` check the DRT path. `tests/edit/runtime/vulkan_export_test.cpp` checks export. `tests/app/editor_parameter_catalog_test.cpp`, `editor_panel_projection_test.cpp`, and `editor_pipeline_command_service_test.cpp` check the editor owner APIs. `PreviewPerformance` records preview timings. |

## Model, history, and transfer

Use `alcedo.adjustment.texture` for the type, `drt.texture` for the instance on the standard
DRT node, and `texture` for the field and scalar JSON key. Derive the instance ID with
`MakeAdjustmentInstanceId` for any other valid DRT node ID. Use signed percentage points
throughout field I/O. Convert to a signed unit amount when the runtime reads the value.
Use the existing scalar model and dirty-field mechanism. Validate a finite number before
mutation. Apply the same numeric range handling as Clarity and reject invalid JSON or edit
types with the field name in the error.

Keep Texture optional in the DRT adjustment array. An absent entry means 0. A projection
reads 0 from an absent entry. No load, read, or package open inserts a model. A first nonzero
write validates the value, then inserts the initialized adjustment before Clarity in the
same owner edit. Later writes update that model. A write of 0 to an absent entry is a no-op.
A reset of a present entry keeps the entry and changes its value to 0. The runtime skips
both neutral forms. Preserve the stored order of the four existing adjustments. The
compiler places the Texture entry immediately before Clarity, even when a valid stored
document orders the existing adjustments differently.

Use the normal document and history encoders. Require the four existing types and allow
at most one Texture of the canonical instance ID. Reject duplicate, misplaced-owner, or
invalid entries. Preserve old document and checkpoint bytes and their root IDs when
reading and saving without edits. Texture history replay uses the field write and can
create the optional entry at its first nonzero edit. Undo to a version before that edit
restores the absent entry. Redo restores the signed value. A package or edit containing the
new type requires a version that reads it. Older readers have their existing unknown-type
or unknown-field error path.

Include Texture in the existing DRT/Post transfer selection. Copying an explicitly selected
neutral Texture clears the target, including when the source entry is absent. Apply Texture
through the same owner write operation for replay, paste, and preset application where the
existing transfer surface offers DRT/Post. Retain the DRT's relative order for the existing
adjustments. The DRT retains Texture ownership when a Color Grade node or mask is selected.

The compiler must handle insertion as a topology change using the existing plan invalidation
path. Amount changes on a present model use parameter invalidation. Mix active Texture in
execution order into `result_content_key.cpp`. Preserve the existing content key for an
absent or neutral Texture. A retry receives the same Texture value and render request
through the existing Vulkan out-of-device-memory retry path.

## Image processing

### Placement and algorithm choice

Run Texture after the display transform, immediately before Clarity. The standard sequence
is Display Transform → Texture → Clarity → Sharpen → Halation → Film Grain, with each existing
skip rule applied. Film Print already creates its internal grain and halation. Its display
output still receives Texture, Clarity, and Sharpen. The diagnostic Film Print output in
scene-linear AP1 skips Texture because that output has no display encoding.

Adobe describes an adjustment that acts on medium-sized detail and affects broad contrast
and saturation less than Clarity. Its public description gives a visual reference for the
effect. Use an edge-aware, undecimated luminance decomposition so the filter can select
detail sizes and reject samples across a strong contour. A plain Difference of Gaussians
gives useful scale selection but can produce light and dark bands near an edge. Guided
filtering provides edge-aware smoothing and is a relevant comparison. Fast Local Laplacian
filtering supports broad multiscale manipulation and is already related to the Local Tone
work in this repository. Its intensity-sampled pyramids are more work than this slider's
two detail bands require. Select the bounded filter below for its fixed neighborhood and
predictable memory use. Measure its quality before making any claim about Lightroom.
[Adobe Texture](https://blog.adobe.com/en/publish/2019/05/14/from-the-acr-team-introducing-the-texture-control)
[Guided Image Filtering](https://people.csail.mit.edu/kaiming/eccv10/index.html)
[Fast Local Laplacian Filters](https://people.csail.mit.edu/hasinoff/pubs/AubryEtAl14-lapfilters.pdf)

### Filter specification

1. Resolve the actual output primaries, transfer function, and luminance scale once per
   frame with `DrtOutputResolver`. Use the same resolved encoding as the DRT or export.
   Reuse the project color conversion functions. For ST 2084, use absolute light divided
   by the project reference white. For HLG, apply the same system transform and inverse as
   the display encoding path. Use the Y row of the selected RGB-to-XYZ matrix for luminance.
   Keep alpha from the source.
2. Let `L = log2(max(Y, 2^-14))` in stops relative to reference white. Smooth in three
   successive stages `B1 = S(L, 1)`, `B2 = S(B1, 2)`, `B3 = S(B2, 4)`. The second
   argument is tap spacing in reference pixels. `S` applies a horizontal pass followed
   by a vertical pass with weights `[1, 4, 6, 4, 1] / 16` at offsets `[-2, -1, 0, 1, 2]`
   times spacing. In each pass use the original `L` as the guide. Multiply each spatial
   weight by `1 - smoothstep(0.10, 0.35, abs(Ltap - Lcenter))` and divide by the sum.
   Split fractional tap positions into adjacent integer taps before applying the range
   weight. The center has positive weight. Clamp taps to the effective image boundary.
3. Compute the Texture detail `D = 0.7 * (B1 - B2) + 0.3 * (B2 - B3)`. Use only
   these two bands. Measure the fine-band magnitude `N` as the RMS of `L - B1` at
   the center and its four immediate neighbors. For positive amounts, multiply `D` by
   `smoothstep(0.25 * N + 0.002, 0.50 * N + 0.004, abs(D))`. This reduces amplification
   where the selected signal is small relative to the finest band. Negative amounts use
   `D` directly. The qualification images must cover high-ISO chroma and luminance noise.
4. With `a = Texture / 100`, set `delta = clamp(gain * a * D, -0.25, 0.25)`, using
   `gain = 0.80` for positive amounts and `0.75` for negative amounts. Multiply linear
   RGB uniformly by `exp2(delta)`. Limit an increase using the available headroom of
   the largest channel in the resolved encoding. Preserve the chromaticity of valid
   pixels and preserve zero luminance. Use the source sample directly for a zero delta.
   Encode the adjusted RGB back into the original output encoding.
5. Convert each reference tap spacing to render pixels with `RenderAxisScale` on each
   axis. Use the same taps, thresholds, and gains in interactive, settled, and export
   renders. The input sampling resolution is the normal resolution of that request.
   The qualified revision records the constants above or replaces them with measured
   values in this section before release.

The operation reads the unmodified DRT output and writes its own destination. Keep Texture
as one entry in the Post write sequence, regardless of the number of internal dispatches.
Use tiled separable work with local memory where profitable. Reuse the existing Vulkan
scene bindings and transient allocation. Use at most two reusable full-frame FP32 luma
scratch planes, including any separately stored guide. For example, keep the filter stages
and the guide in padded workgroup tiles and write the final result directly. Measure the
tiled path with MoltenVK limits as well as Windows Vulkan. Keep scratch live until its last
GPU read. Use normal barriers for each producer and consumer. Zero Texture must allocate
no Texture scratch and dispatch no Texture kernels.

At a viewport edge inside the image, a filter must read neighboring image pixels. Resolve an
integer render-pixel pad per axis from `max(sum(ceil(2 * spacing)), ceil(2 * first_spacing) + 1)`.
The second term covers the fine-band measurement. Pad the actual processing rectangle where
the image has more pixels. Keep the same scale and extend the transform by an integer
translation. Limit padding at the effective image boundary. Retain the original requested
rectangle for publication. Trim the final display output to that rectangle using
`VulkanBackend::CopyTexture2DRegion` or a direct final write where the output binding already
supports the rectangle. The buffer must fit the padded processing dimensions until the trim.
Preserve the visible view and sink coordinates. The padded render extent supplies the display pixels needed by Texture. The source sampling
footprint defines only the required source read region.
At Texture 0 use the existing unpadded path.

## Implementation

Read `AGENTS.md`, the `alcedo-qml-ui` and `alcedo-msvc-cmake` skills, and the
[QML Visual Identity](../../../../alcedo_studio/src/ui/alcedo_main/DESIGN.md) again before
implementation. Use Vulkan only. The editor, background renderer, and export share the
same filter. Report dispatch and allocation errors through the existing Vulkan render error
path. Keep the last successful frame subject to the existing frame owner's policy. Apply
the one existing Vulkan memory retry when applicable. An invalid input publishes no edit
or history row. A render error reports failure to the preview or export caller.

| Phase | Result | Dependency | Estimated diff |
| --- | --- | --- | ---: |
| T1 | Vulkan Texture processor and image invariants | Existing DRT bindings | 650–1,200 lines |
| T2 | Texture value, history, UI, and Post runtime dispatch | T1 | 1,250–1,900 lines |
| T3 | Viewport padding, export checks, and product qualification | T2 | 650–1,350 lines |

The phases keep GPU math, the editor and persistence change, and the viewport render geometry
independently reviewable. Release the feature after T3.

### T1. Vulkan filter

- Add a proposed `edit/runtime/vulkan/vulkan_texture_pass.cpp`, its defining header and kernel
  descriptor, and `edit/runtime/vulkan/shader/texture.slang`. Register Slang entry points with
  the existing Vulkan kernel build in `vulkan/CMakeLists.txt` and register C++ with
  `edit/CMakeLists.txt`. Use descriptive shader names for luminance filtering and reconstruction.
- Define a Texture dispatch that takes a `VulkanRenderDevice`, source and destination
  `FrameSceneBinding` values, signed amount, the resolved geometry, and the output encoding.
  The existing DRT executor will own the dispatch lifetime. It validates extents, requires
  separate source and destination bindings, and writes the destination completely. Bind the
  existing Vulkan transient allocation and recording interfaces.
- Success chain: resolved encoding and render scale → Vulkan scene bindings → luminance
  decomposition → bounded RGB reconstruction → encoded destination. Failure chain: invalid
  dimensions or encoding, allocation failure, or a Vulkan error → native error path →
  render result gives the real error.
- Add Vulkan invariant tests under `VulkanDrtTest`. Check constants, finite range, exact
  zero and alpha identity, and gain on generated patterns. On an 8-reference-pixel sine
  at low contrast, ±100 should change contrast by at least +15% and −15%, respectively.
  On 2- and 64-pixel periods the change should be within 5%. On a 0.5-stop step with no
  detail, require an excursion within 0.005 stop on both sides. Test a one-pixel extent,
  odd extents, saturated RGB, and valid SDR and HDR output. Check that HDR highlights can
  stay above SDR white. Use the test harness for Vulkan-generated invariants and preserve
  evidence of the actual encoding, extent, and input.
- Exit when Vulkan tests show selectivity, neutral identity, finite bounded output, and
  preservation of chromaticity within the existing color tests' numeric tolerance. Record
  peak scratch and measured dispatch cost for native and reduced-resolution renders.

#### T1 implementation record (2026-12-09)

**Status:** Implemented. Vulkan filter invariants passed on Windows.

The pass records one Vulkan dispatch and uses three 36 × 36 FP32 workgroup arrays
(15,552 bytes per workgroup). No full-frame Texture scratch allocation is needed.
The distinct destination remains available to the next Post operation. The
zero-amount entry leaves the source as the output and issues no dispatch.

- Success: encoded source binding → tiled luminance bands → bounded RGB gain → encoded destination.
- Failure: invalid amount, binding, or encoding → exception before dispatch. Vulkan recording
  failures propagate to the render owner.
- Verification: the shared MSVC debug preset built `VulkanDrtTest`.
  `ctest --test-dir build/debug -R '^VulkanDrtTest\.' --output-on-failure` discovered and
  passed 31 tests, including the five new Texture tests. The tests cover the detail bands,
  reduced sampling, the strong contour, neutral and constant inputs, SDR and HDR colors,
  alpha, and invalid amounts. The magnitude tests use generated image invariants.
- Slang and SPIR-V validation passed for the Texture compute entry point. Windows native
  and reduced-sampling invariants ran. Isolated GPU dispatch timing and editor latency
  qualification remain pending.

### T2. Whole-image editor adjustment

- Extend `builtin_type_ids.hpp`, `scalar_operator_model.hpp`, and `adjustment_catalog.cpp`
  for the Texture type. Extend `adjustment_ownership.cpp` and `DrtNodeModel` for optional
  persistence. Apply the edit through the DRT owner and preserve the four existing entries.
- Extend the catalog, field lookup, command service, parser, write, projection, history
  presentation, replay, and transfer mapping identified above. Update the app's
  `editor_adjustment_pipeline.cpp` and `adjustment_transfer_catalog.hpp` field tables.
  Update the English and Simplified Chinese catalogs. Add the row and section title in
  `EditorPostProcessPanel.qml`. Reuse the current stack's projection.
- Extend `graph_compiler.cpp`, `adjustment_runtime.cpp`, `DrtPostExecutor`, the Vulkan DRT
  operations, and `result_content_key.cpp`. Pass nonzero Texture through the normal Post
  schedule to the dedicated filter. Use the same scheduling predicate for execution and
  trace. Skip Texture before resolving encoding when the amount is neutral.
- Success chain: `AdjustmentSlider` → `EditorAdjustmentValueModel` → existing session
  submission → `EditorPipelineCommandService` → DRT model edit → Post projection and preview
  request → `GraphCompiler` → `DrtPostExecutor` → Vulkan Texture → displayed frame. The
  settled write follows the existing publish and history path. Undo/reopen goes through the
  history applier and projection.
- Failure chain: invalid field, invalid value, or invalid owner → existing command error →
  no partial edit or history row. A failed GPU request goes to the existing render error
  path. An older project must open with neutral Texture and no implicit write.
- Test in `GpuDagModelGraphTest`, `GpuDagRawInputTest`, `PipelineDocumentCheckpointTest`,
  `EditorSessionHistoryPortTest`, `EditorParameterCatalogTest`, `EditorPanelProjectionTest`,
  `EditorPipelineCommandServiceTest`, `PipelineHistoryApplierTest`, `AdjustmentTransferCatalogTest`,
  and `DocumentTransferTest`. Cover first insertion, zero with and without an entry, invalid
  input, restore across Undo/Redo and reopen, unchanged old root identity, selecting neutral
  for transfer, parameter updates, dispatch order, Film Print, and Texture at full export
  size. Add `VulkanDrtTest` cases for active Texture with other Post adjustments and for
  exact neutral parity. Verify neutral emits zero Texture dispatches.
- Exit when the editor creates one history entry per settled edit, restores the signed
  amount by version, and sends the same parameter to all render callers. Manually check
  narrow layout, Tab order, keyboard entry/reset, disabled state, and Film Print visibility.

#### T2 implementation record (2026-12-09)

**Status:** Implemented. Windows headless verification passed with the five reproduced baseline
failures excluded.

- Success: Post slider → editor write catalog and DRT target → optional Texture model →
  history and panel projection → compiled Post sequence → Vulkan filter before Clarity.
- Failure and restore: invalid value or identity fails before mutation. History restores the
  absent model with the empty stored parameter object. A first drag that ends at zero
  restores that same state and keeps the history head.
- The Windows shared debug preset built the eleven targeted binaries listed for this phase.
  CTest ran their targeted DRT, model, checkpoint, editor, history, and transfer cases
  with `--output-on-failure`. The final selection passed 566 of 566. That includes 32 Vulkan
  DRT tests, the settled Texture drag with Undo/Redo, optional history replay and reopen,
  explicit neutral transfer, the catalog and projection, and neutral pixel identity.
- Five tests failed with the same assertions on the clean T1 baseline. Four legacy checkpoint
  fixture cases are tracked by [#553](https://github.com/zidage/AlcedoStudio/issues/553).
  The transfer test that rejects the color wheel schema's version field is tracked by
  [#554](https://github.com/zidage/AlcedoStudio/issues/554).
- `qmlformat` parsed the modified panel and `lrelease` compiled both translation catalogs.
  Live UI checks were skipped as requested. The existing catalog, parser, and history
  presentation units remain the owners of their respective field tables and dispatch logic.

### T3. Viewport bounds and qualification

- Extend the `GraphCompiler` call to `ResolveRenderGeometry` to supply processing coverage
  for active Texture. Keep the visible output rectangle in the resolved geometry used by
  the final Vulkan output path. Preserve the original sampling transform up to the integer
  offset. Feed the padded extent through geometry, grading, and DRT/Post. Reuse the Vulkan
  subregion copy at the output boundary. Update the render output key when padded processing
  changes the samples used by the output. Use existing frame and cache owners.
- Success chain: visible request → resolved visible and padded extents → padded render →
  DRT/Post → visible subregion → viewport. Full-frame export uses the full requested image
  extent. Failure chain: invalid geometry or Vulkan copy/dispatch failure → existing frame
  or export error → no successful frame or export result for that request.
- Add `GpuDagRawInputTest` geometry and invalidation checks and `VulkanDrtTest` and
  `VulkanExportTest` qualification cases. Compare overlapping regions from panned renders
  on the same grid with Clarity and Halation at 0 and grain off. In the Texture-adjusted
  overlap, require agreement within 0.005 stop and the same geometry at ROI edges. Also check
  a rotated crop, reduced-resolution preview, 100% preview, resized export, and native export
  for the direction and scale of the effect. Preserve existing no-op output sizes, alpha,
  and viewport placement.
- Exit when the photo quality and performance criteria below pass. Record the actual
  RGBA and scratch allocation deltas, peak GPU memory, and the release-build measurements.

#### T3 implementation record (2026-12-09)

Texture extends the processing grid only for a partial viewport and only within the
edited image. `GraphCompiler` resolves the padded extent and keeps the visible sampling
grid through an integer translation. The display result key includes the visible
rectangle. Vulkan DRT records into a padded RGBA32F image, copies the visible rectangle
to the display result, and releases the padded image to the pool after recording the copy.
The frame and any mask-coverage preview publish the same visible geometry.

- Success: visible request → `ResolveRenderGeometry` → padded grading and `ExecuteVulkanDrt`
  → `CopyTexture2DRegion` → `PresentationGeometry` → visible frame. Full-frame renders
  use the requested extent directly. The linear Negative Scan output bypasses Texture.
- Failure: invalid resolved geometry or a failed Vulkan allocation, dispatch, or region copy
  propagates to the existing frame or export error path.
- Resource use: the visible result is 16 bytes per visible pixel. A padded viewport needs
  a temporary RGBA32F result at 16 bytes per padded pixel through the copy, and the upstream
  RGBA surfaces also use the padded dimensions. The Texture pass still uses 15,552 bytes of
  workgroup memory and no full-image luminance scratch. Peak device memory was not measured.
- The targeted Windows shared debug build and CTest selection are shown below. All 137
  discovered cases passed in 72.83 s. New checks cover the sampling transform of a rotated
  crop, panned overlap through visible edges, Film Print and linear Negative Scan,
  and the effect, output dimensions, and alpha of native and resized RAW exports.
- On the GeForce RTX 3080 with Vulkan 1.4.357, one RAW fixture's summed GPU submission
  time was 142.14 ms at zero and 202.39 ms with Texture at native size. At a 640-pixel
  long edge it was 18.75 ms and 19.65 ms, respectively. These debug measurements cover
  the complete export GPU work. The host did not have the Khronos validation layer.
- `cmd /c scripts\msvc_env.cmd --build --preset win_debug_shared --parallel 4 --target alcedo_main`
  exited successfully with `PROTOC` set to the executable built from the shared Protobuf
  sources. The build compiled the QML panel and translations and linked the application.
- The requested headless run omits the live UI checks, Lightroom comparison, and release
  measurements for slider latency and peak device memory.

```powershell
cmd /c scripts\msvc_env.cmd --build --preset win_debug_shared --parallel 4 --target GpuDagGeometryTest GpuDagRawInputTest VulkanDrtTest VulkanFilmPrintTest VulkanExportTest
ctest --test-dir build/debug -V -R '^VulkanDrtTest\.|^VulkanFilmPrintTest\..*(Texture|RegionAfterAFullFrame)|^VulkanExportTest\..*TextureChangesNative|^GpuDagGeometryTest\.|^GpuDagRawInputTest\.(GpuDagResultContentKey|DrtPost|GpuDagGraphCompiler)'
```

## Qualification and evidence

**Photo quality.** Use actual photos with known rights for portrait skin and hair, textile,
foliage, stone, high-ISO sky or shadows, high-contrast edges, and saturated highlights.
Use fixed input, crop, size, and output encoding. Compare each application's change relative
to its own neutral render. In Lightroom choose at least two positive and two negative settings,
with sharpening, noise reduction, Clarity and Dehaze held constant. Compare Alcedo adjustments
at matched medium-band RMS change in the relevant patch. Inspect neutral and adjusted
exports side by side at 100% and Fit. Record band strength and any loss in important detail.
Measure edge excursions and flat-patch noise changes. Cleaner output wins at matched strength.
Require visible positive detail gain, negative smoothing with natural skin detail, clean
edges, and stable hue in saturated regions. Report a quality improvement only for measured scenes
where Texture reduces a named artifact at matched strength. Keep Lightroom renders in local
evidence only. Automated Vulkan tests verify invariants using generated inputs.

**Interaction speed.** Use a release build and the default Vulkan preview settings. For each
test device, use the same RAW, display transform, viewport size, zoom, and cache state for
Texture, Clarity, Film Grain, and Halation. Choose ALDRT for the primary comparison so all
four controls are enabled. Capture Fit and 100% view with a representative RAW and a large
supported RAW. Run the same drag cadence and collect at least 100 presented interactive
samples and 20 settled samples per control and view. Record p50, p95, frame intervals,
dropped or merged requests, elapsed time from release to the settled frame, GPU stage time,
and peak GPU memory. Use `PreviewPerformance` and the existing render timing records. Texture's
p95 time to a displayed interactive frame and p95 release-to-settled time must each be within
one display refresh period of the slowest of the three peer sliders on the same configuration.
Also test Texture with all three active. Compare the combined render with the same render
with Texture at 0, and require at most one extra refresh period at p95 for the interactive
frame and for the settled frame. Record the screen refresh rate, GPU and driver, RAW pixels,
and decoded and render extents. If the target fails, optimize the same filter and rerun.
The interaction uses the existing input cadence and render quality policy.

**Targeted build and test.** On Windows use the local shared dependencies through the
`CMakeUserPresets.json` include when present. The local `win_debug_shared` and
`win_release_shared` entries inherit the standard presets and keep their respective
`build/debug` and `build/release` output directories in this checkout. Without a local shared
preset file, use `win_debug` and `win_release`. Use the actual vcpkg debug bin directory for
that configuration on `PATH` before test discovery. Example from this worktree:

```powershell
cmd /c scripts\msvc_env.cmd --preset win_debug_shared
cmd /c scripts\msvc_env.cmd --build --preset win_debug_shared --parallel 4 --target VulkanDrtTest
ctest --test-dir build/debug -N -R '^VulkanDrtTest\.'
ctest --test-dir build/debug --output-on-failure -R '^VulkanDrtTest\.'
```

For T2, build the targets named in that phase plus `alcedo_main`, and run the corresponding
test prefixes and new Texture cases. For T3, build `GpuDagRawInputTest`, `VulkanDrtTest`, and
`VulkanExportTest` and run those prefixes after verifying discovery. Use
`cmd /c scripts\msvc_env.cmd --build --preset win_release_shared --parallel 4 --target alcedo_main`
after configuring the matching release preset for interaction measurements. On Linux and
macOS qualify the same controls and exports on Vulkan, including MoltenVK on macOS. Follow
the repository's platform presets and test enable flags. Keep temporary evidence in
`build/tmp/editor_texture/` as required by the repository. Allow 10–20 minutes per Windows
build invocation and continue polling while it makes progress. Use targeted binaries and
suites. Verify QML behavior in the real editor, supplemented by tests of the C++ owners.

For each phase, add a completion record with the branch and revision, changed modules,
primary success and failure paths, exact build and test commands, discovered and passed
counts, failures and skips, manual checks, and the photo and timing evidence that applies.
Record any change to the filter constants and the measurements that justified it.
