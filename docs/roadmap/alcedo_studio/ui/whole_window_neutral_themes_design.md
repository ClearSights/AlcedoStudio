# Whole-window neutral themes

Date: 2026-12-08  
Status: Implemented. Windows release build and targeted tests passed.  
Source revision: `9430e63ae` on upstream `main`

## Product direction

Offer five Alcedo appearance themes: **White**, **Light Gray**, **Medium Gray**,
**Dark Gray**, and **Darker Gray**. Each theme gives the whole application window a
common neutral tone. Use different shades for the toolbar, rails, panels, filmstrip,
and photo surround. Dark Gray uses the larger brightness steps in the Lightroom
Classic window reference.

The five options replace the former session-only Alcedo and Classic choices.
Dark Gray is the default for a fresh install or an unrecognized saved identifier.
Use the Lightroom Classic fill of the same name for the main surface and photo
surround. Use Alcedo's existing component layout, typography, icons, and spacing.
Use softened foregrounds for normal text, icons, and selected text. Reserve
pure black or white foregrounds for an explicitly approved pure black or white
treatment. None of the proposed foreground values reaches either endpoint.

## Reference colors

Use the user's sRGB PNG captures from Lightroom Classic on Windows as the reference
for the four grays. Adobe documents the Fill Color setting under Interface → Background.
[Adobe preferences][adobe]

| Theme | Main surface and photo surround | Evidence |
| --- | --- | --- |
| White | `#FEFEFE` | Provisional. Most frequent value in the earlier [White JPEG][white]. |
| Light Gray | `#D2D2D2` | The PNG's channels are 209 or 210. Representative neutral rounds the mean of 209.5 to 210. |
| Medium Gray | `#808080` | Most frequent RGB triplet in the PNG. |
| Dark Gray | `#404040` | Most frequent triplet in the PNG and on both sides of the photo in the full-window PNG. |
| Darker Gray | `#272727` | Most frequent triplet in the PNG. |

Sample every third pixel inside each swatch, with a 20 px inset. The small
variations between channels in these captures are typically one code value.
Use one equal-channel value for each main surface.

### Dark Gray window reference

The full-window capture shows the Lightroom Classic Library view. Its photo
surround reads `#404040`, the structural side panels `#292929`, the open
panel bodies and lower toolbar `#474747`, the scope well `#383838`, and
the filter field `#525252`. The app header and filmstrip header read
`#000000`. A darker unselected thumbnail cell reads `#575757`, and the
active thumbnail cell reads `#BFBFBF`.

Use the same relative brightness in Alcedo's Editor. Set the app toolbar and
filmstrip header to near-black `#111111`. Keep the rail and panel frame
charcoal, and let the open adjustment body and filmstrip sit above the photo
surround in brightness. Use the existing Alcedo window and control layout.

## Alcedo palette

![Five neutral palettes with photo surrounds, toolbar, panel, and filmstrip swatches](whole_window_neutral_themes_palette.png)

| Role | White | Light Gray | Medium Gray | Dark Gray | Darker Gray |
| --- | --- | --- | --- | --- | --- |
| Main surface and photo surround | `#FEFEFE` | `#D2D2D2` | `#808080` | `#404040` | `#272727` |
| App toolbar and filmstrip header | `#F1F1F1` | `#C6C6C6` | `#8F8F8F` | `#111111` | `#101010` |
| Panel frame and side rail | `#F6F6F6` | `#C9C9C9` | `#8C8C8C` | `#292929` | `#202020` |
| Adjustment panel body | `#F6F6F6` | `#D4D4D4` | `#989898` | `#474747` | `#2D2D2D` |
| Recessed well and plot surface | `#EEEEEE` | `#C4C4C4` | `#878787` | `#383838` | `#252525` |
| Raised dialog and menu | `#FEFEFE` | `#DEDEDE` | `#A1A1A1` | `#474747` | `#353535` |
| Control fill | `#EAEAEA` | `#C5C5C5` | `#949494` | `#525252` | `#3D3D3D` |
| Filmstrip base and thumbnail tiles | `#E8E8E8` | `#C4C4C4` | `#888888` | `#575757` | `#3D3D3D` |
| Primary text and icons | `#303030` | `#2D2D2D` | `#151515` | `#D2D2D2` | `#C8C8C8` |
| Secondary text | `#5C5C5C` | `#4A4A4A` | `#292929` | `#B8B8B8` | `#AAAAAA` |
| High-emphasis selection fill | `#424242` | `#434343` | `#343434` | `#B2B2B2` | `#A0A0A0` |
| Text and icons on high-emphasis selection | `#E8E8E8` | `#E8E8E8` | `#DFDFDF` | `#252525` | `#242424` |
| Active thumbnail fill | `#CCCCCC` | `#AFAFAF` | `#4A4A4A` | `#BFBFBF` | `#AFAFAF` |
| Active thumbnail text and outline | `#303030` | `#2D2D2D` | `#DFDFDF` | `#252525` | `#242424` |
| Focus and essential control outline | `#5B5B5B` | `#505050` | `#303030` | `#C4C4C4` | `#A6A6A6` |
| Decorative divider | `#C6C6C6` | `#A9A9A9` | `#717171` | `#363636` | `#3C3C3C` |

Use primary text for small labels on the Medium Gray canvas, rail, and filmstrip.
Use its secondary text on the brighter adjustment body, dialog, and controls.
In Dark Gray, use secondary text on the panel body and primary text on the brighter
control fill and filmstrip. For active thumbnails, use the paired outline to mark
selection as well as the fill.

The draft targets at least 4.5:1 for normal text and 3:1 for focus and essential
control outlines against adjacent surfaces. Check the color pairs where each role
appears, including hover, pressed, disabled, and alpha-blended states. Use the
selection text role for focus inside an inverted fill where that role provides
the required contrast. [Text contrast][text-contrast] · [Non-text contrast][control-contrast]

## Window coverage

| Area | Intended appearance |
| --- | --- |
| Main shell and navigation | Use the main tone across visible window gaps and background. Use the toolbar role for the app-drawn caption and toolbar. Give window controls and navigation legible icons. Check platform-drawn decorations separately. |
| Welcome and Library | Use the main tone under the welcome view and in open grid areas. Use related tones for cards, collections, Inspector, grid cells, and filters. Keep selected photos visible through a neutral outline. |
| Editor and Compare | Use the same reference tone around the photo and behind both Compare images. Use separate roles for the rail, adjustment body, scopes, and filmstrip. Use the toolbar role for the filmstrip header. Check gaps at different zoom levels and on both sides of Compare. |
| Settings and transient surfaces | Use the raised tone for dialog and popup bodies, including menus, tooltips, search, import, export, and error dialogs. Distinguish focus, selection, and disabled states in each theme. |
| Image and semantic colors | Keep render, export, and display profile operations independent of appearance. Preserve the meaning of color labels, tool overlays, status colors, and scope channels. Check the contrast of marks drawn over photographs separately. |

### Settings interaction

Reuse **Settings → Language / Theme → Theme**. List the five names from White
through Darker Gray. Reuse the existing Settings selection and confirmation path.
Apply the confirmed choice in the current session and store it per installation
user. Closing without confirmation discards the pending choice. The control
keeps its current keyboard navigation and exposes the text of the selected item
to assistive technology.

The approved White palette uses `#FEFEFE`. Its Lightroom Classic reference
measurement uses the published JPEG listed above.
Platform-drawn decorations retain the platform's appearance.

## Source audit and proposed ownership

| Owner | Behavior at the source revision | Proposed change |
| --- | --- | --- |
| [AppTheme](../../../../alcedo_studio/src/ui/alcedo_main/app_theme.cpp) | Stores the in-memory index for Alcedo and Classic and emits `ThemeChanged`. Some roles assume a dark base, including selection text and slider handles. | Keep one palette owner. Store a validated, stable theme identifier in `QSettings` and map it to semantic surface and text roles. Load the setting before QML creates the first window. Resolve and validate the new choice before publishing it. |
| [Settings](../../../../alcedo_studio/src/ui/alcedo_main/qml/SettingDialog.qml), [Main](../../../../alcedo_studio/src/ui/alcedo_main/qml/Main.qml), and shared QML controls | Settings reads `availableThemes` and writes the index on confirmation. Qt Quick uses Basic, while Main still declares `Material.*` colors. | Retain the model-driven picker. Use Basic-aware palette roles or explicit `AppTheme` bindings in shared controls. Replace dark-only assumptions where they affect a supported state. |
| [Editor workspace](../../../../alcedo_studio/src/ui/alcedo_main/qml/EditorWorkspace.qml), [viewport renderer](../../../../alcedo_studio/src/ui/editor_rhi/editor_viewport_renderer.cpp), and [Compare](../../../../alcedo_studio/src/ui/alcedo_main/qml/EditorComparisonView.qml) | The Editor uses an opaque RHI item, and [the composite pass](../../../../alcedo_studio/src/ui/editor_rhi/viewport_composite_pass.cpp) clears to black. Compare uses a QML card fill. | Bind the same photo-surround role to both viewers. Pass the Editor color through the existing item and renderer synchronization. Repaint the presentation with the current image textures and the new clear color. |
| [Design rules](../../../../alcedo_studio/src/ui/alcedo_main/DESIGN.md) and [component guidance](../../../VI/README.md) | Describe the two dark themes and document semantic color roles. | Define the new tone families and paired roles. Update component review instructions with the final theme set. |

See the [unified workspace plan](qml_editor_rhi_unified_workspace_plan.md) for
workspace ownership and the [visual literal checklist](qml_visual_literal_review_checklist.md)
for the token review. Upstream tracks ignored Material settings in [issue #590][590].
[PR #908][908] records the earlier work on Tone Curve contrast across the two dark themes.

## Proposed implementation and verification after approval

Read the current repository instructions and applicable skills before implementation.
Both phases below belong to the same release. Review the whole-window result before
exposing the new choices in production Settings.

| Phase | Result | Estimated changed lines |
| --- | --- | ---: |
| 1 | Add palette definitions, preference handling, shared control roles, and contrast tests. | 450–850 |
| 2 | Apply the palettes throughout the app, finish the picker and viewer bindings, update the design rules, and verify the full window. | 750–1600 |

1. **Palette and preference.** Add the five semantic palettes to `AppTheme`.
   Define each foreground with its intended surface. Verify stable identifiers
   and round-trip persistence with isolated settings. An invalid selection or
   failed write leaves the active palette in place and produces an error.
   An absent or unrecognized saved identifier starts in Dark Gray.
2. **Apply to the full window.** Map each surface in the coverage table to
   `AppTheme`. Route the photo-surround value through the RHI item and Compare
   view. Change and reopen each theme in Settings. Check Library, Editor, Compare,
   the welcome screen, dialogs, popups, focus, and empty and loading states.
   Inspect English and Simplified Chinese at normal and high DPI.

```text
Confirm Settings → AppTheme validates the choice → save the preference
  → publish ThemeChanged → QML refreshes → viewport clears with the new color

Invalid choice or write failure → report the preference error
  → leave the previous palette visible → keep the choice available for correction
```

Use targeted tests for palette contrast, preference persistence and failed writes,
QML token binding, and compositor pixels. Check that a background change leaves
the photo sample identical and changes only pixels outside the photo. Use the
existing [UI test registrations](../../../../alcedo_studio/tests/ui/CMakeLists.txt),
including `MainQmlWorkflowTest`, `EditorComparisonViewQmlTest`, and
`ViewportCoverageCompositeTest`, where the fixtures exercise the affected behavior.
Review the real application on Windows, macOS, and Linux. Record the commands,
platform, test counts, and any manual coverage gaps after implementation.

For Windows, build selected targets through `cmd /c scripts\msvc_env.cmd --build
--preset win_debug --target <targets> --parallel 4` from PowerShell. Use
`macos_debug` for macOS and the upstream `debug` preset for Linux. Run the relevant
test cases with `ctest -R '<behavior names>'` from the configured build directory,
with the repository's runtime environment. Store temporary evidence under
`build/tmp/`.

### Phase 1 completion record (2026-12-08)

**Status:** Implemented and verified on Windows.

```text
AppTheme first read → load ui/theme → resolve stable identifier → expose palette
Settings Done → validate index → sync QSettings → update palette → emit ThemeChanged
Invalid index or write error → keep current palette → offer correction in Settings
```

`ApplicationThemeTest` passed all four tests in the Windows release build.
The tests cover Dark Gray startup, the five approved swatches and contrast pairs,
a live update with restore in a new process, rejected indices, and a failed write.

### Phase 2 completion record (2026-12-08)

**Status:** Implemented and verified with targeted Windows tests.

```text
Settings confirmation → ThemeChanged → refresh Qt Quick palette and semantic roles
  → EditorViewportItem sets photoSurroundColor → renderer synchronizes
  → clear the Editor and Compare margins and composite the current photo textures
```

Qt Quick follows the live palette on the existing window. Compare uses the same
renderer and theme token as the Editor. Its loading cover uses that token as well.
Closing Settings without applying a pending choice keeps the active palette.

| Windows release target | Cases run | Result |
| --- | ---: | --- |
| `MainQmlWorkflowTest` | 1 | Settings recolors the open window, saves the choice, and discards a later canceled selection. |
| `EditorFilmstripQmlTest` | 2 | Active thumbnail, caption, rating overlay, and Library selection checks passed. |
| `EditorAdjustmentHeaderQmlTest` | 2 | Header roles and panel load checks passed in all five themes. |
| `EditorComparisonViewQmlTest` | 2 | Compare cover and render-state interaction checks passed. |
| `ViewportCoverageCompositeTest` | 5 | Vulkan test output confirmed that surround changes recolor the margins and preserve the photo pixels. The four existing slot cases also passed. |

Built `alcedo_main` and the six test targets through
`scripts\msvc_env.cmd --build --preset win_release --target ... --parallel 4`.
Ran the case filters directly from the release runtime directories.
All 16 focused cases passed, including the four Phase 1 cases.
Qt bytecode compilation passed for the 25 changed QML files.
This verification covers the Windows test fixtures. Visual checks in the
interactive application and runtime checks on macOS and Linux remain unverified.

[adobe]: https://helpx.adobe.com/lightroom-classic/desktop/introduction-to-lightroom-classic/setting-preferences-lightroom.html#interface
[white]: https://havecamerawilltravel.com/wp-content/uploads/2019/02/lightroom-image-background-color-white-1.jpeg
[text-contrast]: https://www.w3.org/WAI/WCAG22/Understanding/contrast-minimum.html
[control-contrast]: https://www.w3.org/WAI/WCAG22/Understanding/non-text-contrast.html
[590]: https://github.com/zidage/AlcedoStudio/issues/590
[908]: https://github.com/zidage/AlcedoStudio/pull/908
