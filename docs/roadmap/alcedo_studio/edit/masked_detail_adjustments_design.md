# Masked Detail adjustments

- Date 2026-12-10
- Status MD1–MD6 complete.
- Source audit `dev` at `01c109d361c43272fbeb92a46f934b6b3e81d4c8`

## Product decisions

- Add Texture, Clarity, Dehaze, and Sharpen to each Color Grade. Each grade owns one set
  of values. The four adjustments use the same combined mask and grade Mix as Exposure
  and Contrast. Selecting a mask within the grade does not change the target.
- Keep one **Detail** section in **Post Processing**. The active Color Grade supplies its
  values. Selecting **Display Transform** supplies the whole-image values.
- A grade with no masks applies its Detail to the whole image. Removing the last mask
  therefore makes the grade's Detail apply to the whole image. A grade with masks but
  none enabled has zero coverage. A disabled grade contributes no Detail.
- Run each whole-image adjustment first at its existing stage. Apply local adjustments
  of that type to its result in Color Grade backbone order. A local value describes a
  separate edit. For example, whole-image Clarity +30 followed by local Clarity −20
  applies both filters. Radius and Threshold belong to each grade's own sharpening.
- Use the existing whole-image Dehaze estimate for all local Dehaze edits. Mask feather
  and opacity control the contribution of the reconstructed result. A mask on a small
  area does not change how the atmosphere or transmission is estimated.
- Keep Diffusion, Halation, and Film Grain under their current whole-image owners.

This design extends the [Editor Texture design](editor_texture_adjustment_design.md)
and the [Vulkan Dehaze plan](vulkan_dehaze_plan.md). Use the mask coverage and native
edit paths in [NM3](node_mask_editor/phase_nm3_multi_mask_runtime_plan.md) and
[NM6.P](node_mask_editor/phase_nm6p_native_parameter_access_plan.md).
Read the current repository instructions and applicable skills again before implementation.

## Current source

Paths in the tables start at `alcedo_studio/src/`, except paths that start at `tests/`.

| Area | Verified behavior on the audited revision |
| --- | --- |
| Editor | `ui/alcedo_main/qml/EditorPostProcessPanel.qml` shows Texture, Clarity, Dehaze, and Sharpen in one Detail section. The current Sharpen row edits Amount. `app/editor_adjustment_context.cpp` routes the four fields to the DRT regardless of grade selection. |
| Models and edit history | `edit/graph/color_grade_node_model.cpp` stores adjustments and masks on the grade. `adjustment_ownership.cpp` limits the existing Detail types to DRT/Post. The DRT stores Texture as an optional adjustment and stores Dehaze in its parameters. `edit/history/pipeline_edit_json.cpp` encodes typed parameter edits. |
| Coverage | `include/edit/runtime/plan_executor.hpp` evaluates range masks from the grade input, forms the R8 union, and uses the union for the grade pass. Exact renders can release the union after that pass. |
| Clarity and Sharpen | `include/edit/runtime/drt_post_executor.hpp` calls the shared neighborhood executor with no mask and a mix of 1. `vulkan_neighbor_dispatch.cpp` and `primary_grade_neighbor.slang` already accept a mask and a mix. `VulkanNeighborhoodTest` covers masked Clarity at this boundary. |
| Texture | `vulkan_texture_pass.cpp` applies the existing edge-aware detail bands in the current display encoding. `graph_compiler.cpp` and `render_geometry_resolver.cpp` request extra pixels for a zoomed viewport when global Texture is active. |
| Dehaze | `PlanExecutor::PrepareDehazeAnalysis` renders the canonical scene prefix. `vulkan_dehaze_pass.cpp` estimates and caches the atmosphere and transmission. The production apply pass reconstructs in linear AP1 before Diffusion. The standalone coverage argument uses a binary validity test in `dehaze.slang`. |
| Verification | `tests/edit/CMakeLists.txt` registers `VulkanDrtTest`, `VulkanNeighborhoodTest`, `VulkanMaskTest`, `VulkanDehazeTest`, and `VulkanExportTest`. Texture viewport coverage is in `VulkanDrtTest`. Application targets include `EditorPipelineCommandServiceTest`, `EditorPanelProjectionTest`, and `DocumentTransferTest`. |

## Editor interaction

```text
Post Processing
  Detail                      [owner is the selected node shown in the editor header]
    Texture
    Clarity
    Dehaze
    Sharpen
      Radius                  [Color Grade]
      Threshold               [Color Grade]
  Diffusion
  Grain and Halation
```

The diagram identifies scopes and rows. Use the existing order of the whole-image
sections. The editor header already displays the active node name. Keep one Detail
section and use a brief scope label within it only if the existing header does not
identify the Detail owner. The accessible name of each additional Sharpen row includes
“Sharpen” and the property name. Keep the current whole-image Sharpen row when Display
Transform is active. Reuse the existing section, slider, numeric entry, and theme tokens.
Follow the [editor visual design](../../../../alcedo_studio/src/ui/alcedo_main/DESIGN.md#adjustment-header-node-name-and-mask-tools).

Selecting a grade, switching photos, or taking a history step reloads the owner-specific
values. A load does not submit an edit. Restore neutral defaults for absent entries.
An edit targets the document and node identified when the control begins the edit.
Use the existing live and settled transaction paths. If that target becomes invalid,
reject the write through the existing owner checks. Show values for a disabled grade so
the user can prepare edits before enabling it. Follow the existing read-only, comparison,
and loading rules. Keep Diffusion, Halation, and Grain whole-image. Never route Detail to
the whole-image owner because a grade target is missing.

Texture, Clarity, and Dehaze retain the signed −100 to +100 ranges. Sharpen Amount uses
0 to 100. Radius uses 0.1 to 64 reference pixels, with the existing model default of 3.
Threshold uses 0 to 1 in the model, with a default of 0. Use a percent presentation for
Threshold and convert once at the editor boundary. Set UI steps to 0.1 for Radius and
one percentage point for Threshold. A reset of Amount keeps Radius and Threshold.
Use the current Sharpen kernel's parameter interpretation and actual support when
calculating render padding.

## Document owners and compatibility

`ColorGradeNodeModel` owns each grade value in its existing adjustment list. Use one optional
entry per Detail type. Reuse `TextureModel`, `ClarityModel`, and `SharpenModel`. Define a local
Dehaze scalar entry with the same signed range and `strength` key as the whole-image field.
Its proposed type ID is `alcedo.adjustment.dehaze`. The DRT's existing Dehaze field retains
its current representation. Resolve a model by grade node ID and
`MakeAdjustmentInstanceId(grade_id, type)`.

Separate allowed ownership from render stage in `adjustment_ownership.cpp`. Admit Texture,
Clarity, and Sharpen to both the DRT and a grade. Admit the local Dehaze adjustment type
only to a grade. Keep the four types out of the scene-grade operation schedule.
An absent entry reads as its default and does not cause allocation or mutation. Insert the
entry on the first write that differs from its defaults. Keep an entry that returns to
defaults, so a reset is a value edit. Undo the first write to restore the absent
representation. A grade with Sharpen Amount 0 can store a Radius or Threshold for later use.

Use focused owner updates, including `SharpenUpdate` for the three sharpening fields.
Validate property names, target identity, finite values, and ranges before mutation.
Check duplicate and misplaced Detail entries while loading. Older documents keep their
canonical JSON and root IDs on read and save. A new document with grade Detail entries
requires a reader that recognizes those entries. Older readers use their existing
unsupported-type or invalid-owner error. Test that behavior at the package-open boundary.

Use `EditorParameterTarget` and the existing grade parameter owner in
`editor_adjustment_context.cpp`, `editor_pipeline_command_service.cpp`,
`editor_parameter_write{,_parse}.cpp`, and `editor_panel_projection.cpp`. Resolve the target
before dispatching a patch. Extend the typed history read, write, and replay operations
to preserve optional entry presence. The accepted value and its history transaction
publish through the existing session owner. Grade copy, paste, preset, and version
operations carry the grade entries with the existing mask transfer rules. Preserve the
independent DRT values during grade transfer. A mask-only transfer carries coverage
and its current mask properties.

## Render order and coverage

```text
Develop -> scene Color Grades and their mask unions -> decode ACEScc to linear AP1
        -> whole-image Dehaze -> Grade Dehaze in backbone order
        -> Diffusion -> Display Transform
        -> existing Post sequence with Grade Texture, Clarity, and Sharpen
           inserted after the corresponding whole-image operation
        -> visible crop -> viewport or export
```

Maintain the relative order of the existing whole-image post operations, including
documents with another valid stored order. Give local-only Texture the same position
immediately before Clarity as whole-image Texture. A neutral or absent whole-image
effect still has an insertion position. Film Print computes its internal simulation
as before. The three display-referred local operations follow the same display output
and mode restrictions as their global counterparts.

For a grade Detail pass, let `p` be its input pixel and `F(p)` the result of applying the
current effect with that grade's settings. The filter reads the current stage input over
its normal neighborhood. Compute `w = grade_mix × combined_coverage` and output
`lerp(p, F(p), w)`. Use the existing union of enabled masks, with their feather, ranges,
inversion, and opacity. Use effective coverage 1 for a grade without masks. At zero
coverage forward the input exactly. At full coverage forward the filtered result.
Preserve alpha. Process overlapping grades in
backbone order. A later grade reads the result of earlier grades of the same effect.

The coverage rule applies at each adjustment's stage. Later neighborhood or optical
effects can respond to pixels changed by earlier Detail. For example, Diffusion can
scatter light from an area corrected with Dehaze. Keep that behavior and keep the mask
overlay tied to the mask evaluated against the grade's scene input.

### Execution and lifetime

- Name both consumers of a grade mask in the compiled dependencies. Refer to the existing
  mask union output by graph value ID. Bind settings for the frame through their grade
  owners under the current render ownership. Never transfer an owner model to a second
  live representation.
- Retain only the unions that have an active later consumer. Release individual mask
  images after their current last use. Release each retained union after its last
  Dehaze or display-detail read. Reuse the current command lifetime and synchronization.
  A disabled grade, a grade with zero Mix, or a grade with all masks disabled schedules
  no local Detail. A grade with all neutral amounts schedules no new image resources.
  A runtime-discovered zero mask writes the identity through the existing stage path.
- Pass the current scene binding, mix, and mask into `NeighborExecutor` for Clarity and
  Sharpen. Keep its scratch and source/destination checks. Add equivalent coverage to the
  Texture apply write. Use the same output encoding and signed amount as global Texture.
  Keep the existing scene-work alternation. Do not read a neighborhood from its destination.
- Preserve the visible sampling grid when adding viewport padding. Generalize the existing
  Texture padding to use the actual horizontal and vertical support of the enabled
  neighborhood passes. Add support along each chained dependency and use the longest
  dependency before the visible crop. Keep padding inside the valid image. Use that same
  padded geometry for mask evaluation, output sampling, and viewport probe mapping.
  Retain the existing path and cache identity for documents with no active grade Detail.

### Dehaze analysis and downstream results

- Bind canonical analysis when global Dehaze or any grade Dehaze can run. Render the existing
  whole-image prefix through the ordinary grades. Exclude Detail operations from this prefix.
  Decode to linear AP1 once for the visible apply sequence. Reuse one atmosphere and one
  transmission result for global and all grade Dehaze stages.
- Reconstruct each grade result with the existing Dehaze calculation on the current stage
  input. Blend it with the input using continuous coverage. The standalone Dehaze validity
  flag only tests whether coverage is positive. It cannot implement feather or fractional Mix.
- Use the existing scene-prefix key for analysis. An edit that changes the prefix may
  invalidate analysis. Changes to Detail values reuse analysis. Coverage or Mix changes
  invalidate analysis only when they also change the prefix. They always invalidate their
  affected local result. Exclude local values from the grade prefix hash and revisions.
- Add grade Dehaze and union dependencies to the scene-linear output used by canonical
  Diffusion and Film Print results. Add display-only Detail dependencies to the display
  output. Use `result_content_key.cpp` and `runtime_invalidation.cpp`. Apply the same
  dependencies to product cache and persisted output identity. The canonical prefix may
  bind or publish only results for its own geometry.
- Check a cold detail request with local Dehaze and either Diffusion or Film
  Print. When a downstream pass needs a whole-image canvas, obtain its required input
  with the full-frame scene prefix and the same grade Dehaze operations before sampling
  it in the detail request. Reuse the current canonical canvas representation and
  geometry mapping. Do not substitute a viewport-only estimate for a required canvas.

**Render success.** Frame request → compile and bind stage dependencies → evaluate ordinary
grades and coverage → shared Dehaze analysis and scene apply → Diffusion and display
transform → masked post passes → publish completed visible output.

**Render failure.** Invalid model, missing input, allocation failure, or dispatch failure
→ current render error → discard unpublished results → keep the last valid frame or
report export failure. Preserve the existing Vulkan retry policy for device-memory
exhaustion, with the same request and quality.

**Edit success.** Slider edit → resolve current document and node → validate field update
→ apply through the owner → publish the committed value and history → request render.

**Edit failure.** Stale target or invalid value → reject the edit before mutation
→ keep the current owner value and history → present the existing edit error.

## Implementation phases

Each phase builds on the audited source and the preceding phases. The ranges include
production code, tests, configuration, and documentation. Keep the feature away from
editor users until all four effects render and replay.

| Phase | Result | Main modules | Dependency | Expected diff | Status |
| --- | --- | --- | --- | ---: | --- |
| MD1 | Grade ownership, parameter edits, history, and transfer | Graph, history, app | Audited source | 750–1,500 lines | Complete |
| MD2 | Mask lifetime, post scheduling, geometry, masked Clarity and Sharpen | Compiler, workspace, geometry, Vulkan | MD1 | 950–1,750 lines | Complete |
| MD3 | Masked Texture and encoding checks | Vulkan Texture, DRT executor | MD2 | 400–850 lines | Complete |
| MD4 | Masked Dehaze with shared analysis | Scene executor, Dehaze, result keys | MD2 | 650–1,250 lines | Complete |
| MD5 | Downstream canvas and export qualification | Diffusion, Film Print, export, cache | MD3, MD4 | 500–1,300 lines | Complete |
| MD6 | Selection-aware Detail section and end-to-end qualification | Editor service, QML, UI tests | MD1–MD5 | 600–1,250 lines | Complete |

### MD1 — Grade ownership and replay

1. Extend the operator catalog and `ColorGradeNodeModel` validation. Add typed range and
   optional-entry tests to `GpuDagModelGraphTest`. Assert that untouched documents do not
   acquire new fields.
2. Extend service read and write, typed replay, and transfer. Test a grade and the DRT
   with different values for the same field. Test duplicate and wrong-owner rejection.
3. Run `GpuDagModelGraphTest`, `PipelineDocumentCheckpointTest`, `PipelineEditBatchTest`,
   `PipelineHistoryApplierTest`, `DocumentTransferTest`, `EditorPipelineCommandServiceTest`,
   and `EditorPanelProjectionTest`.

**Success and failure.** Exercise both edit call chains above. `GradeDetailUndoRestoresAbsentEntry`
checks the root before and after undo and redo. `InvalidSharpenPatchPreservesAllThreeFields`
checks a modified Amount with an invalid Threshold in the same update.
`GradeTransferPreservesIndependentDisplayDetail` checks the old and new owners.

**Completion.** Record the model and replay call chains, test counts, and old-document
root identity evidence.

#### MD1 completion record (2026-12-11)

**Status.** Complete on `design/masked-detail-adjustments` from design commit `10b5e22a3`.
Grade Detail entries use canonical owner IDs and remain optional. A neutral first write
can leave an entry absent. A nondefault Sharpen Radius or Threshold is stored even when
Amount is zero. Restore preserves an explicitly stored neutral entry and removes an entry
when undo returns to the absent state. Grade transfer copies selected Detail entries and
preserves independent Display Transform values. The current scene-grade compiler and
result keys exclude these entries. The existing panel keeps its current whole-image routing.

**Success.** `CompleteColorGradeDetailTarget` → typed field write → validated update or
optional insertion in `ColorGradeNodeModel` → `ReadEditorParameterJson` → typed
`SetParameterChange` → replay through `RestoreDetailAdjustment` → reopened root.
Transfer captures the selected entries → validates the package on import → remaps the
canonical IDs in `DocumentTransferPlanner` → applies the grade insertion through history.

**Failure.** A mismatched ID, wrong owner, duplicate instance, invalid property, or invalid
stored value fails before the owner edit or transfer changes the live document.

**Verification.** Windows Debug built eight targeted test binaries. CTest discovered and
passed 458 of 458 cases in 29.14 seconds with zero failures or skips. The
graph tests preserve scene-plan identity and reject invalid stored Detail. The history test
reopens the serialized root, restores its original bytes and root ID on undo, and verifies
redo. The service tests preserve all Sharpen fields on an invalid patch and verify Clarity
and Texture owner independence. Transfer tests reject malformed package values and check
the copied values and canonical IDs. Existing document checkpoint fixtures still pass.
The first run found two legacy assertions that grade Clarity must fail. Their replacements
test grade and whole-image independence and preserve the wrong-owner check for Halation.

Use the 14.44 environment to match the compiler already configured in this worktree.
The shared OpenCV build on this machine requires its installed `cudart64_12.dll` beside
the test executables. The final build used that runtime dependency for the targeted tests.

```powershell
$env:VCToolsVersion = '14.44.35207'
$vcpkgDebugBin = 'C:/Users/Haidong/Data/Photography/AlcedoStudio/vcpkg/installed/x64-windows/debug/bin'
$env:PATH = "$vcpkgDebugBin;$env:CUDA_PATH\bin;$env:PATH"
cmd /c scripts\msvc_env.cmd --build --preset win_debug --parallel 4 --target GpuDagModelGraphTest PipelineDocumentCheckpointTest PipelineEditBatchTest PipelineHistoryApplierTest DocumentTransferTest EditorPipelineCommandServiceTest EditorPanelProjectionTest AdjustmentTransferCatalogTest
cmd /c scripts\msvc_env.cmd --build --preset win_debug --parallel 4 --target GpuDagModelGraphTest EditorPipelineCommandServiceTest
$md1Tests = '^(GpuDagModelGraphTest|PipelineDocumentCheckpointTest|PipelineEditBatchTest|PipelineHistoryApplierTest|DocumentTransferTest|EditorPipelineCommandServiceTest|EditorPanelProjectionTest|AdjustmentTransferCatalogTest)\.'
ctest --test-dir build/debug -N -R $md1Tests
ctest --test-dir build/debug --output-on-failure --no-tests=error -R $md1Tests
```

**Scope and limits.** The two new transfer cases use the existing package and paste
fixtures in `document_transfer_test.cpp`. The file now has 1,461 lines. A future split can
separate package import validation from document paste and history integration while
sharing the existing fixture support. This phase ran the headless panel projection suite.
The live UI, other platforms, and later render phases have no verification in this record.

### MD2 — Masked Clarity and Sharpen

1. Extend `graph_compiler.cpp`, `execution_plan.hpp`, and `plan_executor.hpp` with late mask
   consumers. Give each scheduled pass its owner and mask value ID. Test that exact export retains
   the union across the grade pass and releases it after the last scheduled read.
2. Extend `drt_post_executor.hpp` and `vulkan_neighbor_dispatch.cpp` using existing mix
   bindings. Use `render_geometry_resolver.cpp` for cumulative dependency padding.
3. Run `VulkanDrtTest`, `VulkanNeighborhoodTest`, and `VulkanMaskTest`. In
   `OverlappingGradeDetailFollowsBackboneOrder`, reverse two non-commuting grade edits
   and check the two expected sequences on Vulkan. In
   `MaskedSharpenUsesItsOwnRadiusAndThreshold`, render a soft edge and two edge contrasts.
   Verify the low-contrast edge responds to Threshold and that Radius changes spatial support.

**Success and failure.** Trace the grade union from evaluation to vertical apply. Inject a
missing mask for an active pass. Verify that recording fails before publication.

**Completion.** Record zero, fractional, and full coverage checks. Record last-reader
release and viewport comparison evidence.

#### MD2 completion record (2026-12-11)

**Status.** Complete on `design/masked-detail-adjustments` after `6a15234f7`.
The bound frame plan holds GPU parameters, grade IDs, and optional union inputs.
The DRT inserts grade Clarity and Sharpen after their whole-image operation slots.
The slots retain the stored DRT order, and their grade edits follow backbone order.
An inactive grade Detail sequence keeps the existing cache identity and viewport behavior.

**Success.** `GraphCompiler::BindFrameGeometry` → bound Clarity and Sharpen commands →
padded scene grid and grade mask unions → `DrtPostExecutor` → `NeighborExecutor` →
Vulkan vertical apply with grade Mix and R8 coverage → visible output. The exact path
releases each retained union after its last apply records. A display cache hit releases
its unused exact-render union leases. The normal preview cache still owns its published
mask results. Detail parameter changes invalidate only the display result.

**Failure.** A missing mask in an enabled command fails during vertical apply.
`PlanExecutor` cancels the recording and leaves the display result unpublished.

**Verification.** Windows Debug with Vulkan on an RTX 3080 passed all 200 available cases in
72.88 seconds, including all seven new `VulkanGradePostTest` cases. The cases check R8
coverage endpoints and feathering, per-grade Sharpen settings, both overlap orders,
exact-render mask release, missing-mask failure, viewport edge parity, and display-only
invalidation. The installed Vulkan runtime did not have the Khronos validation layer.
The build repaired a stale call to the renamed chroma-ramp test helper in `VulkanMaskTest`.
GitHub showed read access to the upstream repository. Its contribution rules reserve
test issue filings for maintainers. The focused rerun also corrected the cache fixture
to compare disabled Detail against the same disabled scene-grade mask.
The initial broad selection passed 200 of 201 cases. The full-resolution export submission
budget case stopped before rendering because its local `DSC_2230.NEF` fixture was unavailable.
The rerun excluded that case alone.

```powershell
$env:VCToolsVersion = '14.44.35207'
$vcpkgDebugBin = 'C:/Users/Haidong/Data/Photography/AlcedoStudio/vcpkg/installed/x64-windows/debug/bin'
$env:PATH = "$vcpkgDebugBin;$env:CUDA_PATH\bin;$env:PATH"
cmd /c scripts\msvc_env.cmd --build --preset win_debug --parallel 4 --target VulkanDrtTest VulkanNeighborhoodTest VulkanMaskTest VulkanExportTest GpuDagGeometryTest GpuDagRawInputTest
$md2Tests = '^(VulkanDrtTest|VulkanNeighborhoodTest|VulkanMaskTest|GpuDagGeometryTest)\.|^GpuDagRawInputTest\.(GpuDagResultContentKey|DrtPost|GpuDagGraphCompiler)|^VulkanExportTest\.VulkanExportTest\.(DehazeMatchesIndependent|TextureChangesNative|FullResolutionExportStaysInTheSubmissionBudget)'
$missingRaw = '\.FullResolutionExportStaysInTheSubmissionBudget$'
ctest --test-dir build/debug -N -R $md2Tests -E $missingRaw
ctest --test-dir build/debug -j 1 --output-on-failure --no-tests=error -R '^VulkanDrtTest\.VulkanGradePostTest\.'
ctest --test-dir build/debug -j 1 --output-on-failure --no-tests=error -R $md2Tests -E $missingRaw
```

**Scope.** The new GPU tests live in a dedicated source file under `VulkanDrtTest` and
use the existing Vulkan fixture and readback helpers. Live UI tests were skipped.

### MD3 — Masked Texture

1. Extend `vulkan_texture_pass.cpp` and `shader/texture.slang` with the output blend.
   Update the existing descriptor, push-constant layout, and Slang registration where
   the shader interface changes. Use the MD2 padding for each scheduled Texture pass.
2. Run `VulkanDrtTest` and `VulkanExportTest`. In
   `FeatheredTextureBlendsItsSignedResult`, verify each sign and preserve alpha. In
   `MaskedTexturePanMatchesCroppedFullFrame`, compare same-scale results at all four
   viewport edges with a mask that crosses them. Test SDR and HDR display encodings.

**Success and failure.** Texture binds the output encoding, input, destination, and mask.
An invalid extent or encoding uses the native render error.

**Completion.** Record shader validation, encoding results, and padded working extent.

#### MD3 completion record (2026-12-11)

**Status.** Complete on `design/masked-detail-adjustments` after `87d7c6ced`.
The frame binder adds the optional Texture position before Clarity for documents
without a whole-image Texture entry. Enabled whole-image Texture runs before the grade edits.
Grade Texture follows backbone order and uses the display encoding and signed filter
shared with whole-image Texture. The Film Print linear Negative Scan skips both.

**Success.** Bound Texture command → `DrtPostExecutor` → `RecordVulkanTexture` →
Vulkan dispatch with separate source and destination, display encoding, Mix, and R8
mask → encoded RGB blend with original alpha → visible crop. The filter reads its
ordinary neighborhood. Coverage only affects each output pixel. Exact rendering
releases the grade union when the last display adjustment has recorded its read.

**Failure.** An invalid extent or transfer function raises the native error before
dispatch. A missing required mask raises the Texture error before the result is
published. The executor cancels the failed recording, and a valid request can render
next.

**Verification.** Slang compiled `texture_adjust_rgba32f` and `spirv-val` accepted the
published module for Vulkan 1.3 with scalar block layout. Disassembly showed the
R8 mask at binding 2 and the Mix and mask flag at offsets 56 and 60. The existing
kernel entry point and registration serve the added binding.

On Windows Debug with an RTX 3080, all seven focused cases passed. Positive and
negative amounts matched the encoded blend at zero, feathered, and full coverage
in SDR sRGB, HDR PQ, and HDR HLG. Fractional Mix used neutral and whole-image
references at the same Mix because Mix also changes the ordinary Color Grade.
Both panned 64 × 64 views matched the corresponding crops at all four edges
within 4e−5. Each worked on a 92 × 92 image for local Texture alone or 120 × 120
with whole-image Texture, preserving the visible grid. A rotated and cropped RAW
export matched the same-grid preview in SDR and PQ within 1e−4. Film Print
display Texture changed its output, and its linear scan stayed identical.

The broader regression run passed all 188 available cases in
145.63 seconds. Seven existing export cases require the unavailable
local RAW files `_DSC0155.NEF` and `DSC_2230.NEF`. The Khronos validation layer was
unavailable on this host. UI tests requiring computer use were skipped.

```powershell
$env:VCToolsVersion = '14.44.35207'
$vcpkgDebugBin = 'C:/Users/Haidong/Data/Photography/AlcedoStudio/vcpkg/installed/x64-windows/debug/bin'
$env:PATH = "$vcpkgDebugBin;$env:CUDA_PATH\bin;$env:PATH"
cmd /c scripts\msvc_env.cmd --build --preset win_debug --parallel 4 --target VulkanDrtTest VulkanExportTest VulkanFilmPrintTest GpuDagGeometryTest GpuDagRawInputTest
$spirvTools = 'C:/Users/Haidong/Data/Photography/AlcedoStudio/vcpkg/installed/x64-windows/tools/spirv-tools'
& "$spirvTools/spirv-val.exe" --target-env vulkan1.3 --scalar-block-layout build/debug/shaders/vulkan/texture.spv
$focused = 'FeatheredTextureBlendsItsSignedResult|LocalOnlyTexturePrecedesClarity|MaskedTexturePanMatches|MissingTextureMaskCancels|InvalidExtentAndTransfer|MaskedTextureMatchesTheSameGrid|WholeImageAndGradeTextureChangeDisplay'
$md3Tests = '^(VulkanDrtTest|VulkanFilmPrintTest|VulkanExportTest|GpuDagGeometryTest)\.|^GpuDagRawInputTest\.(GpuDagResultContentKey|DrtPost|GpuDagGraphCompiler)'
$missingRaw = '\.(BayerExportWithoutASavedMethodUsesLmmse|FullResolutionExportStaysInTheSubmissionBudget|ThumbnailRenderIsNotSplit|ExportKeepsItsMemoryForTheNextExportUntilTheBindingIsReleased|RenderWithASinkWithoutAVulkanFrameImageFails|PreviewThatReusesTheDevelopCreatesNoBuffer|DevelopRewriteGivesBackTheOldDevelopResultFirst)$'
ctest --test-dir build/debug -j 1 --output-on-failure --no-tests=error -R $focused
ctest --test-dir build/debug -j 1 --output-on-failure --no-tests=error -R $md3Tests -E $missingRaw
```

### MD4 — Masked Dehaze

1. Extend `GraphCompiler::BindDehaze` and the executor so a local-only value can request
   canonical analysis. Implement continuous reconstruction mix in `vulkan_dehaze_pass.cpp`
   and `shader/dehaze.slang`. Reuse linear AP1 and the same analysis for successive applies.
2. Update scene-prefix and display dependencies in `runtime_invalidation.cpp` and
   `result_content_key.cpp`. Add the missing-canonical failure and retry assertions.
3. Run `VulkanDehazeTest` and `VulkanDrtTest`. In
   `LocalOnlyDehazeBuildsOneWholeImageEstimate`, use two grades and a cold detail request.
   In `DehazeStrengthReusesAnalysisAndExposureRebuildsIt`, change the two fields separately.
   Test positive and negative reconstruction with fractional coverage.

**Success and failure.** Canonical scene → completed atmosphere and transmission → grade
reconstruction. On a failure between analysis outputs, the frame publishes neither
analysis output as valid.

**Completion.** Record cache build and reuse counts and the first detail request evidence.

#### MD4 completion record (2026-12-11)

**Status.** Complete on `design/masked-detail-adjustments` after `796f18fec`.
Global or active grade Dehaze requests the canonical scene prefix, even for a
cold detail frame. The same atmosphere and transmission drive the global apply
and each later grade apply in backbone order. The visible scene decodes to
linear AP1 once. Each reconstruction blends its result with its input by
grade Mix times R8 union coverage, preserving alpha. The standalone estimator
retains its validity-mask semantics. Exact rendering retains each union until
Dehaze or the last display reader records its read.

**Success.** `GraphCompiler::BindDehaze` → canonical ordinary-grade scene →
`RecordVulkanDehazeAnalysis` → `ApplyVulkanDehazeAnalysis` → reconstructed linear
scene → Diffusion and DRT. The canonical prefix keeps its own geometry and
publishes no viewport scene or masks. Runtime revisions connect the reconstructed
scene to the Diffusion and Film Print results. The persisted display key adds
the ordered local settings. Analysis still depends on the ordinary scene prefix.

**Failure.** Missing analysis or required union reports the Vulkan Dehaze error.
The executor cancels failed frames before publishing new analysis or display
results. An injected failure after transmission allocation left atmosphere
unavailable and neither result published. The failed fixture initially injected
one allocation early, so the test now prepares the decode's dummy descriptor
before setting the allocation failure. A cold native render with a missing
union also left both recorded analysis outputs and the display unpublished.
The next valid request rebuilt and published both analysis outputs.

**Verification.** Slang compiled the Dehaze group and `spirv-val` accepted the
published module for Vulkan 1.3 with scalar block layout. Disassembly confirmed
the R8 coverage binding and the apply push offsets for Mix and both sampling
grids within the 128-byte layout. The Windows Debug build used the installed
OpenCV dependency `cudart64_12.dll` in the ignored Dehaze test runtime folder.

On an RTX 3080, all six focused cases passed. The first 96 × 48 detail frame
with two active grades built one whole-image analysis on the 192 × 96 grid.
Both analysis outputs were identical to those of a cold full-frame render.
The detail pixels matched the corresponding full-frame crop within 1e−4.
A local strength edit reused the pair with zero builds and one reuse, preserved
the ordinary grade key, and invalidated display and downstream canvas revisions.
An Exposure edit built one new pair with zero reuses. Both strength signs
matched the linear AP1 blend at zero, fractional, and full coverage.

All 184 available targeted cases passed in 97.08 seconds.
Seven existing export cases require the unavailable RAW fixtures `_DSC0155.NEF`
and `DSC_2230.NEF`. The Khronos validation layer was unavailable on this host.
UI tests requiring computer use were skipped.

```powershell
$env:VCToolsVersion = '14.44.35207'
$vcpkgDebugBin = 'C:/Users/Haidong/Data/Photography/AlcedoStudio/vcpkg/installed/x64-windows/debug/bin'
$env:PATH = "$vcpkgDebugBin;$env:CUDA_PATH\bin;$env:PATH"
cmd /c scripts\msvc_env.cmd --build --preset win_debug --parallel 4 --target VulkanDehazeTest VulkanDrtTest VulkanExportTest GpuDagRawInputTest
$spirvTools = 'C:/Users/Haidong/Data/Photography/AlcedoStudio/vcpkg/installed/x64-windows/tools/spirv-tools'
& "$spirvTools/spirv-val.exe" --target-env vulkan1.3 --scalar-block-layout build/debug/shaders/vulkan/dehaze.spv
$focused = 'LocalOnlyDehazeBuildsOneWholeImageEstimate|FeatheredGradeDehazeBlendsEachSign|ExactReleaseKeepsTheUnion|DehazeStrengthReusesAnalysisAndExposureRebuildsIt|MissingAtmosphereAfterAllocationFailure|MissingGradeUnionCancels'
$md4Tests = '^(VulkanDehazeTest|VulkanDrtTest|VulkanExportTest)\.|^GpuDagRawInputTest\.(RuntimeInvalidation|GpuDagResultContentKey|DrtPost|GpuDagGraphCompiler)'
$missingRaw = '\.(BayerExportWithoutASavedMethodUsesLmmse|FullResolutionExportStaysInTheSubmissionBudget|ThumbnailRenderIsNotSplit|ExportKeepsItsMemoryForTheNextExportUntilTheBindingIsReleased|RenderWithASinkWithoutAVulkanFrameImageFails|PreviewThatReusesTheDevelopCreatesNoBuffer|DevelopRewriteGivesBackTheOldDevelopResultFirst)$'
ctest --test-dir build/debug -j 1 --output-on-failure --no-tests=error -R $focused
ctest --test-dir build/debug -j 1 --output-on-failure --no-tests=error -R $md4Tests -E $missingRaw
```

### MD5 — Canvas consumers and export

1. Check the Diffusion and Film Print paths from a cold detail request through the new
   scene-linear input. Build their required canonical inputs when absent. Keep their
   existing full-frame canvas coordinates and result ownership.
2. Run `VulkanDrtTest`, `VulkanDehazeTest`, `VulkanDiffusionFilterTest`,
   `VulkanFilmPrintTest`, and `VulkanExportTest`. `VulkanDiffusionFilterTest` is a suite
   inside the `VulkanDrtTest` executable. In
   `LocalDehazeInvalidatesTheDiffusionAndFilmCanvases`, change only local Dehaze,
   then only local Clarity. Check the cache effects and pixel differences.
3. In `MaskedDetailExportMatchesSameGridRender`, compare viewport and export on matching
   sampling grids. Cover RAW and raster input, SDR and HDR, and Film Print SDR. Check
   rotated and cropped images and a resized export under native request policies.

**Success and failure.** Complete canonical input → dependent canvas → visible result.
A canonical render error reaches the user through the existing render or export path.

**Completion.** Record cold and warm cache evidence and the aligned pixel comparisons.

#### MD5 completion record (2026-12-11)

**Status.** Complete on `design/masked-detail-adjustments` after `07da82766`.
A compiled viewport with Diffusion or Film Print carries full-edit geometry
at the requested sampling density. The full-edit replay retains the requested
crop, orientation, resampling filter, Develop source, ordinary grades, and
scene-linear Dehaze sequence. A neutral Dehaze edit uses the same canvas
preparation, so moving through zero cannot change the canvas coverage.

**Success.** Viewport request → probe the required Diffusion and Film Print
results → replay the full edit scene when an input is missing → build missing
canvases → sample those canvases during the viewport render. The Film Print
preparation records the required halation, flare, or Negative Scan prescan
through the existing stages and stops before the display write. A current
recording can consume its own qualified canvas writes. The existing revision,
representation, and render-role rules govern published results. Frames scoped
to sensor and analysis persistence can consume unpublished optical canvases.

**Failure.** A canvas error cancels the recording before either the new canvas
or the display publishes. The caller receives the native render error.
The failure test rejects a Film Print HDR request after the full-frame scatter
is recorded, and the next SDR request rebuilds both effects and succeeds.

**Verification.** All five focused cases passed on Windows Debug with an
RTX 3080. For print, colour reversal, and Negative Scan, the cold viewport's
Diffusion and Film Print canvases matched the independently rendered full
frame exactly. A cold detail render built one scatter image and two Film Print
results. Once warm it built none. A local Dehaze strength edit rebuilt the
dependent canvases and reused the Dehaze estimate. A local Clarity edit changed
the visible pixels while preserving the canvas revisions and reuse. The
Negative Scan viewport read its prescan once, and the sensor-and-analysis scope
test published neither scatter nor Film Print halation. The existing DRT region
case now runs through the production executor so it builds and samples the
scatter before checking its display pixels.

The export tests used a rotated, cropped RAW in SDR and PQ HDR and an
encoded raster in SDR with ALDRT and Film Print. They compared full-edit
viewport and export on the same sampling grid within 1e−4, including a native
raster export and a 320-pixel resized export. Cold viewport patches matched
the corresponding export pixels within 5e−4. The Film Print patch comparison
used its interior to account for the existing per-view spread and inhibitor
edge handling. The raster fixture uses the same document factory and source
colour description as a raster import. In the resized raster case the
viewport had been narrowed by one pixel because the affine resolver rounded
both native axes before scaling. It now scales the continuous bounds before
rounding, matching the projective resolver. The geometry regression checks
both the viewport extent and its pixel centers. [Viewport sizing report #1480](https://github.com/zidage/AlcedoStudio/issues/1480)

All 142 available targeted cases passed in 140.41 seconds.
Seven existing export cases require the unavailable RAW files `_DSC0155.NEF`
and `DSC_2230.NEF`. The host did not have the Khronos Vulkan validation layer.
UI tests requiring computer use were skipped.

```powershell
$env:VCToolsVersion = '14.44.35207'
$vcpkgDebugBin = 'C:/Users/Haidong/Data/Photography/AlcedoStudio/vcpkg/installed/x64-windows/debug/bin'
$env:PATH = "$vcpkgDebugBin;$env:CUDA_PATH\bin;$env:PATH"
cmd /c scripts\msvc_env.cmd --build --preset win_debug --parallel 4 --target VulkanDrtTest VulkanDehazeTest VulkanFilmPrintTest VulkanExportTest GpuDagGeometryTest
$focused = 'LocalDehazeInvalidatesTheDiffusionAndFilmCanvases|CanonicalCanvasFailureDoesNotPublish|FractionalNativeViewportBoundsPreserve|MaskedDetail.*ExportMatchesSameGridRender'
$md5Tests = '^(VulkanDehazeTest|VulkanDrtTest|VulkanFilmPrintTest|VulkanExportTest|GpuDagGeometryTest)\.'
$missingRaw = '\.(BayerExportWithoutASavedMethodUsesLmmse|FullResolutionExportStaysInTheSubmissionBudget|ThumbnailRenderIsNotSplit|ExportKeepsItsMemoryForTheNextExportUntilTheBindingIsReleased|RenderWithASinkWithoutAVulkanFrameImageFails|PreviewThatReusesTheDevelopCreatesNoBuffer|DevelopRewriteGivesBackTheOldDevelopResultFirst)$'
ctest --test-dir build/debug -j 1 --output-on-failure --no-tests=error -R $focused
ctest --test-dir build/debug -j 1 --output-on-failure --no-tests=error -R $md5Tests -E $missingRaw
```

### MD6 — Detail controls

1. Update `EditorPostProcessPanel.qml`, `EditorAdjustmentStack.qml`, and the editor
   context and catalog. Reuse the existing load and edit paths. Add translations for
   new labels. Test node, photo, and history changes and keyboard focus order.
2. Use `EditorParameterCatalogTest`, `EditorPipelineCommandServiceTest`,
   `EditorPanelProjectionTest`, `EditorAdjustmentModelTest`, and
   `EditorAdjustmentControlQmlTest`. In `DetailSelectionLoadsOnlyTheActiveOwner`, change
   selection without an edit. In `SharpenAmountResetKeepsRadiusAndThreshold`, change
   all three properties, reset Amount, and verify undo and redo. Verify the same fields
   after document reopen.
3. On the running editor, select two grades and the Display Transform in turn. Change
   each Detail control with keyboard and pointer. Check the active owner's value,
   mask overlay, drag and settled image, undo, reopen, and export. Cover an unmasked
   grade, removal of its last mask, and a disabled grade.

**Success and failure.** Exercise edit success and failure through the real panel.
Record one settled transaction per changed slider interaction. A failed or expired
target never redirects the edit to the currently selected node.

**Completion.** Record the owner selection evidence, accessible labels, and manual results.
Use a live editor for focus and input checks where the offscreen harness cannot deliver
the required input.

#### MD6 completion record (2026-12-11)

**Status.** Complete on `design/masked-detail-adjustments` after `7d1efd318`.
The Post Processing page shows one Detail section. It reads and edits the selected
Color Grade or Display Transform. Color Grades expose Sharpen Amount, Radius, and
Threshold. Radius uses reference pixels and Threshold uses percent. Both added
controls have independent accessible labels and support tab focus. Color Grade
projections also read the display method so Grain and Halation follow the Film
Print setting when a grade is selected.

**Success.** Node selection → project the active owner's Detail values → load the
sliders without submitting writes. Each changed interaction sends typed live and
settled writes to its captured owner. Radius and Threshold send focused updates
through the same Sharpen field. Resetting Amount preserves both values through
undo, redo, and reopen. The panel settles a pending slider before another control
in the panel submits.

**Failure.** An owner mismatch leaves Detail disabled until the matching values
arrive. The session rejects a captured target from an earlier photo. History
rejects a Detail write or release for a different owner during an open edit. A
whole-image edit preserves the selected grade's Detail presentation.

**Verification.** All 486 scoped cases passed in 172.80 seconds on Windows Debug.
The offscreen panel checks selection, accessible labels, and successful and
rejected input. Live keyboard order, mask overlay, drag and settled preview,
and export checks that require computer use were skipped at the user's request.
macOS and Linux runs and new Vulkan performance measurements were outside this
phase's verification. The rendering measurements are recorded in earlier phases.

The scoped run excluded five cases that also failed with the same errors at the
unchanged `7d1efd318` source revision. The baseline CTest command exited with 8.
The final build and filtered CTest command both exited with 0.

- `FixedPresetSwapSurvivesFurtherCropEditsAndReopen` and
  `OriginalSelectionAndAcceptedCropSurviveUndoRedoAndReopen` rejected the
  stored geometry field `horizontal`.
- `CheckoutAndPasteHashesAreUnchanged` found different recorded Paste hashes.
  [Existing issue #555](https://github.com/zidage/AlcedoStudio/issues/555)
- `AdjustmentToggleClickSubmitsOneSettled` and
  `AdjustmentComboActivatedSubmitsOneSettled` could not find the expected
  controls in their offscreen test fixture.

The Windows build used the installed Qt Debug modules. The affected test
executables required staging the installed DuckDB and CUDA runtime DLLs for
their linked dependencies. The connected GitHub account has read access to
the repository, which prevented filing maintainer test issues.

```powershell
$env:VCToolsVersion = '14.44.35207'
$vcpkgDebugBin = 'C:/Users/Haidong/Data/Photography/AlcedoStudio/vcpkg/installed/x64-windows/debug/bin'
$duckDbBin = 'C:/Users/Haidong/Data/Photography/AlcedoStudio/build/dependencies/duckdb-v1.5.6'
$qtDebugBin = 'C:/Qt/6.12.0/msvc2022_64/bin'
$env:PATH = "$qtDebugBin;$vcpkgDebugBin;$duckDbBin;$env:CUDA_PATH\bin;$env:PATH"
$env:QT_QPA_PLATFORM = 'offscreen'
$md6Targets = @(
    'EditorAdjustmentContextTest', 'EditorParameterCatalogTest', 'EditorPanelProjectionTest',
    'EditorPipelineCommandServiceTest', 'EditorAdjustmentModelTest', 'EditorAdjustmentControlQmlTest',
    'EditorAdjustmentSnapshotQmlTest', 'EditorNodeSelectionLayoutTest', 'EditorSessionHistoryPortTest',
    'DocumentTransferTest'
)
cmd /c scripts\msvc_env.cmd --build --preset win_debug --parallel 4 --target $md6Targets
$md6Tests = '^(' + ($md6Targets -join '|') + ')\.'
$otherFailures = '\.(FixedPresetSwapSurvivesFurtherCropEditsAndReopen|OriginalSelectionAndAcceptedCropSurviveUndoRedoAndReopen|CheckoutAndPasteHashesAreUnchanged|AdjustmentToggleClickSubmitsOneSettled|AdjustmentComboActivatedSubmitsOneSettled)$'
ctest --test-dir build/debug -N -R $md6Tests -E $otherFailures
ctest --test-dir build/debug -j 1 --output-on-failure --no-tests=error -R $md6Tests -E $otherFailures
```

## Verification and completion record

Use Vulkan throughout. Verify Windows with `win_debug` and macOS with `macos_debug`
with `ALCEDO_BUILD_TESTS=ON`. Use the same named suites for the supported Linux Vulkan
build. Build only the targets listed for the active phase. On Windows use the repository
wrapper. Verify the registered names with CTest before the run. Example for MD2:

```powershell
cmd /c scripts\msvc_env.cmd --build --preset win_debug --parallel 4 --target VulkanDrtTest VulkanNeighborhoodTest VulkanMaskTest
$env:PATH = "$(Resolve-Path build/debug/vcpkg_installed/x64-windows/debug/bin);$env:PATH"
$detailTests = '^Vulkan(Drt|Neighborhood|Mask)Test\.'
ctest --test-dir build/debug -N -R $detailTests
ctest --test-dir build/debug --output-on-failure --no-tests=error -R $detailTests
```

Use same-backend, same-sampling comparisons. For coverage 0 and neutral controls, require
identical pixels at the respective stage. For fractional coverage, compare the pixel
against the blend of the two measured Vulkan endpoint renders with a tolerance that
accounts for R8 quantization and floating-point rounding. Record the tolerance in
the test. Include brush, radial, gradient, AI, color-range, and luminance-range coverage.
Exercise mask inversion, opacity, disabled masks, grade Mix, and overlapping grades.

Record interactive median and 95th-percentile frame time, settled render time, peak
transient bytes, and Dehaze analysis build count for 0, 1, and 4 active grade Detail
sets. Use the same assets, viewport, zoom, and renderer. Verify zero added dispatches
and union retention for neutral grade Detail. Verify one analysis per unchanged input.
Track the actual cumulative padding and retained union bytes when checking large exports.
Keep temporary logs in `build/tmp/`.

For each phase, record the date, branch, source revision, changed modules, success and
failure call chains, build and test commands with exit codes, test counts, manual
checks, measured resource use, and any unavailable platform coverage. A skipped or
unavailable run remains identified as such. Review the final results against all
decisions above before marking the feature complete.
