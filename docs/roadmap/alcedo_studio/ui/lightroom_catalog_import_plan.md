# Import Lightroom Classic Catalog

- Date — 2026-11-29
- Status — Phases 1–5 complete on Windows.
- Branch — `feature/lightroom-catalog-import`, created from `feature/photo-pick-flag` at `d08e258e2`

## Product decisions

**File → Import Lightroom Catalog…** brings Lightroom Classic organization into the open Alcedo
project. The importer matches source photos to existing Alcedo photos by original file path. It
imports star ratings, Pick and Reject flags, regular Collections, and both kinds of Lightroom stack.
Collections link to existing Alcedo photos. The operation is a metadata migration.

- Fill a zero rating with a Lightroom rating from one to five stars. Preserve every existing
  nonzero Alcedo rating.
- Fill an Unflagged photo with a Lightroom Pick or Reject. Map Reject to Alcedo's Delete mark.
  Preserve an existing Alcedo Pick or Delete mark. The two marks use one field.
- Create regular Lightroom collections as editable Alcedo Collections. Preserve the collection
  sets that contain them. Include empty regular collections. Smart Collections, Quick Collection,
  publish services, and output creations are outside this import.
- Keep a folder stack when at least two members match. Keep the Lightroom cover when it matches.
  Otherwise, use the first matched photo in Lightroom stack order. Report partial and skipped
  stacks in the import result.
- Keep collection stacks independently from folder stacks. Show a collection stack only in its
  owning Collection. Keep the Lightroom member order and cover within that Collection.

The stored default represents both an unset and an explicitly cleared rating or flag. A first
import can fill either. Explain this in the review dialog. A repeat import preserves a value cleared
after an earlier import evaluated that field.

### Evidence from the two supplied files

The read-only comparison used normalized Windows paths. It did not look up or open photo files.

| Source data | Result against the saved Alcedo project |
| --- | --- |
| 9,416 Lightroom entries | 9,407 unique matches and nine without a match |
| Star ratings | 6,811 matches can fill zero stars. Preserve 92 existing ratings where both sides are rated, including eight different values. |
| Flags | All 1,736 Picks and 89 Rejects match. The saved project has zero Delete marks. |
| 820 folder stacks | 817 full matches, two partial stacks with the original cover, and one with no matches. The approved rule can create 819 folder stacks in this project. |
| Four regular collections | All 666 memberships match. The catalog's one set contains six Smart Collections and has no regular descendants. |
| Seven collection stacks in one regular collection | All 59 members match. Each group overlaps a folder stack. Three use a different cover from their folder stack. |

## Current owners and integration base

- [`photo_flag.hpp`](../../../../alcedo_studio/src/include/image/photo_flag.hpp) defines the three
  values on the requested base. `ImagePoolService::SetPhotoFlag` writes through `ImageStore` and
  updates the live image under the pool lock. The rating path in `ImageController` updates EXIF
  display metadata. `ImageMapper` writes the derived `Image.rating` column.
- `AlbumBrowseService::CreateFolder` and `LinkFilesToFolder` use `SleeveServiceImpl` to create
  Collections and link existing File IDs. Sleeve owns the folder tree, reference counts, and
  `FolderContent`. Its current public operations commit separately.
- `SourcePathKey` in `utils/file/source_file.cpp` defines Alcedo's existing path comparison.
  `Image.image_path` holds the original path. `FileImage` links it to a Library File ID.
- [`TopToolbar.qml`](../../../../alcedo_studio/src/ui/alcedo_main/qml/TopToolbar.qml) owns the File
  menu. `AppDialogs.qml` owns native file selection. `ApplicationModuleHost` exposes project
  services to QML. `BackgroundTaskController` and `ApplicationCloseCoordinator` track work that
  must finish before project close.
- The requested base contains the Pick feature. The stack store and complete Library stack display
  are on the separate stack history. `dev` at `5d7e127cf` already integrates both features. Use
  that merge as the integration reference. Bring in the completed stack series before implementing
  the importer. `feature/library-photo-stacking` alone contains the owner but lacks the display query.
- Both feature lines used project version `0.16.0` before integration. `dev` writes `0.18.0`.
  Assign the next available project metadata version after integration. Validate pre-stack `0.15.0`,
  each `0.16.0` schema, and the combined schema using their actual tables and columns. Reuse the
  integrated legacy Delete mark migration. The packed header continues to carry the project DB.

Related plans are [Photo Pick Flag](photo_pick_flag_plan.md),
[Album Sorting, Grouping, and Import Time](album_sort_group_and_import_time_plan.md), and
[Mounted Folder](../storage/mounted_folder_plan.md). Read
`docs/roadmap/alcedo_studio/ui/library_photo_stacking_plan.md` at the integrated revision.

## Interaction

1. Add **Import Lightroom Catalog…** under File. Enable it when a project is open for edits and
   the project can start a Library write operation.
2. Open a native file picker for one `.lrcat` file. Start inspection after selection. Show
   **Reading Lightroom catalog…** while the background task runs.
3. Show the catalog and destination project names. Show matched and unmatched photo counts.
   Show new ratings, Picks, Delete marks, Collections, and stacks. Show counts for retained
   Alcedo values, partial stacks, skipped items, and path ambiguities. Offer the details on demand.
4. Start the project update when the user selects **Import**. Use **Cancel** during review.
   Disable confirmation when there are zero changes or while a write is active. Keep the project
   open until its active write has committed or rolled back.
5. Show the committed counts and specific reasons for omissions. Offer **Show Collections** if
   the operation created Collections. Preserve the current Library selection until the user selects
   that action. Mark the project as changed after commit. Use the normal **Save Project** flow to
   write the packed project file.

Use `qsTr`, the shared dialog components, and `appTheme` tokens. Give the review title focus on
open. Use the standard keyboard order through details, Cancel, and Import. Escape closes review.
At narrow widths, wrap labels and scroll the details while the actions stay visible. Show read,
format, permission, and write errors with the failed operation and its reason. An inspection error
offers a return to the file picker. A write error reports rollback and offers a fresh review.

## Source and path rules

Read `.lrcat` with SQLite through a project application service. Link the SQLite C API privately.
Use a read-only connection and a single read transaction, including committed pages in an active
SQLite write-ahead log. Keep the catalog and original photos outside the write path. SQLite can
need access to the WAL index for a read transaction. Report the SQLite error when it cannot open
that view. See [SQLite WAL and read-only databases](https://www.sqlite.org/wal.html).

Read supported fields with fixed prepared queries. Validate the schema before reading. Treat an
unreadable database or an unrecognized required schema as an inspection error. Distinguish absent
optional features in a known schema from an unsupported schema. Check the value range and type of
each rating, flag, stack position, and source ID. Source records that contradict each other must
carry source IDs and a reason in the report. Protect the project from writes based on those records.

- Join `Adobe_images.rootFile` to `AgLibraryFile`, `AgLibraryFolder`, and `AgLibraryRootFolder`.
  Use the root's `absolutePath`, the folder's `pathFromRoot`, and the file's `idx_filename`.
  Validate that the folder and file components stay relative to the recorded root.
- Read `Adobe_images.rating` and `Adobe_images.pick`. The latter stores `1`, `0`, and `-1` for
  Pick, Unflagged, and Reject. A null or zero rating supplies no star action. An Unflagged
  source supplies no flag action. See [LightCraft's catalog reader](https://github.com/storytold/lightcraft/blob/main/crates/engine/src/lightroom_catalog.rs).
- Normalize both sides with `SourcePathKey` after confirming local absolute paths. This permits
  matching an offline photo from its recorded path. On Windows it folds case and normalizes
  separators. Use platform path semantics on macOS. Require one Lightroom original and one
  live destination File. Report ambiguous paths and unmatched entries. Ignore virtual-copy rows
  as independent photo identities. Report their excluded Collection and stack memberships.
- Use `AgLibraryCollection` and `AgLibraryCollectionImage` for regular collection hierarchy and
  membership. Use the native Alcedo Collection sort. Stack order is a separate stored property.
- Use `AgLibraryFolderStackImage` and `AgLibraryCollectionStackImage` for ordered memberships.
  Read the cover from the respective stack data row. Validate the header, unique member positions,
  and cover before discarding unmatched entries. Retain source order among the surviving members.
  Import a collection stack when its full membership and cover can be linked in that Collection.
  Report an incomplete collection stack with its missing members. Import the matched Collection
  links independently of this check. See Adobe's [collections](https://helpx.adobe.com/lightroom-classic/desktop/organize-photos-in-lightroom-classic/photo-collections.html)
  and [stack scope](https://helpx.adobe.com/lightroom-classic/desktop/organize-photos-in-lightroom-classic/grouping-photos-stacks.html) documentation.

## Destination identity and stack scope

Create a catalog-named group under Collections. Resolve a sibling name collision with a numeric
suffix through the existing Collection naming rules. Use a catalog's `Adobe_storeProviderID` and
its object IDs to recognize imports from the same catalog. A missing catalog ID is an unsupported
source identity. A same-named Alcedo Collection has its own identity and is safe from the import.

Store a compact import identity table in the project database. Store the catalog ID, object type,
stable source ID, and optional Alcedo object ID. Use the source UUID for photos and stacks and the
source collection ID for collection objects. Record rating and flag evaluations separately when
Lightroom supplies a value. Record already-occupied as well as newly filled fields. Use the table
to skip previously evaluated fields and already imported Collections or stacks on repeat import.
Newly eligible objects can import. Local edits to existing imports remain authoritative. Keep a
source identity when the user deletes an imported object so repetition cannot recreate it.

Extend the existing stack owner with two scopes. A Library stack has no Collection ID. A Collection
stack uses the ordinary, editable Collection's ID. Enforce one membership per File per scope in
`PhotoStackStore`. Change the member primary key to `(stack_id, file_id)`. Index it by `file_id` for
scope lookups and deletion. Check same-scope uniqueness under the existing owner transaction.
Preserve IDs, order, and covers of existing stacks when assigning them Library scope.

In an imported regular Collection, select only stacks whose Collection ID matches the active
Collection. Use that rule even when the Collection has zero saved stacks. In All Photos, disk
folders, and other existing views, keep the current Library stack projection. Apply stack scope
before filter-first projection, expansion, counts, page limits, and file navigation. Route stack
actions in an imported Collection to its own scope. Removing a Collection link repairs only its
Collection stack. Deleting a File globally repairs all its memberships. Deleting a Collection
removes its stack headers and members in the same project update.

If an existing stack in the target scope contains an incoming member, report the conflict and
preserve the existing stack. Keep that source stack unapplied. An exact match of all members,
their order, and the cover counts as already present. A membership in another scope is valid.
Alcedo keeps expansion state in the current Library view as it does for existing stacks.

## Apply through the project owners

Add a project-scoped `LightroomCatalogImportService` for inspection and apply. The inspection result
owns the selected catalog's minimal source facts and proposed writes until review closes. The
proposed writes contain target IDs and operation values. A scoped destination read supplies the
preview. At apply, resolve paths and derive the actions again under the project write scope. If
the actions differ from the confirmed proposal, return the new proposal for review before any
write. Use the same source facts for the revised proposal.

Use one project write for photo marks, Collection links, stack relations, and import identities.
Build it on the existing database write transaction and owner locks. Add scoped writes to the
existing owners so they can share the transaction. Avoid calls that start a nested transaction or
publish independently. The mark write must keep stored rating columns, rating metadata, and live
image values consistent. It must read dirty image marks through the pool owner before applying.
The Sleeve write must preserve reference counts and include dirty folder state through its owner.
Use the current dirty list and transaction recovery for any Sleeve changes made before commit.
Image and view notifications follow commit. Return changed IDs and committed counts.

Apply uses an app-owned Library write task. Serialize with the existing project write scopes and
join through the existing close coordinator. Use a consistent lock order verified against the
rating, flag, mount, and file removal paths. A failed precondition or database write rolls back the
whole update. Dispose of unapplied source facts when review closes. This flow uses an explicit
confirmation and the project owner's existing serialization.

**Success call chain**

`TopToolbar → AppDialogs → project import controller → LightroomCatalogImportService::Inspect`
→ SQLite read transaction → destination path comparison → review → `Apply`
→ Sleeve, image, and stack owners under one project transaction → commit → Library refresh.

**Failure call chain**

Picker cancellation closes the picker. Inspection failure returns an error to review. A changed
destination returns new counts for confirmation. A write failure rolls back, restores pending
owner changes, and reports the error to the controller. Each failure leaves any prior user edits
available in the project.

## Implementation phases

These estimates include production code, tests, build edits, and documentation. Read `AGENTS.md`
and the applicable planning, QML, and Windows build skills again before implementation. Keep the
phases independently testable. Split one if its proposed changes approach 2,000 lines.

| Phase | Deliverable | Estimated changed lines |
| --- | --- | ---: |
| 1 | SQLite reader and path matching | 1,000–1,400 |
| 2 | Scoped stack persistence, import identity schema, and cleanup | 1,200–1,700 |
| 3 | Scoped stack projection and actions | 1,000–1,500 |
| 4 | Project import transaction and identity | 1,200–1,750 |
| 5 | File menu, review, and result | 950–1,400 |

### Phase 1 — Read catalog data and match paths

Use `alcedo_studio/src/app/lightroom_catalog_reader.cpp` and its defining header for the proposed
reader. Add SQLite discovery through CMake and check the packaged dependency on both
platforms. Keep SQLite details within the reader. Add the path read through the existing element
store using `Image` and `FileImage`. Read only the columns needed for path matching.

1. Add catalog format identification and the photo and Collection queries.
2. Add folder and Collection stack queries. Validate source IDs and mark invalid records in results.
3. Project matched photos into File IDs. Track the reason for each unresolved member.

Call chain is fixture or service → source read transaction → validation → path comparison. A read
or schema error returns a diagnostic before the destination can start an update.

Build and run `LightroomCatalogReaderTest` and `LightroomPathMatchTest`. Verify
`ReadsCommittedCatalogRowsFromWalWithoutChangingCatalog`,
`DistinguishesRegularCollectionsFromSmartRules`, `ReadsBothStackScopesAndTheirCovers`,
`ReportsAmbiguousDestinationPathWithoutSelectingAFile`, and
`MatchesOfflineOriginalUsingItsStoredPath`. Use synthetic SQLite fixtures. The reader must return
the expected IDs, values, membership, and order without access to the original photo files.

#### Phase 1 completion record — 2026-11-29

The reader and matcher are complete. The branch includes the completed stack series from
`feature/library-photo-stacking-PR5` (`f6ef9d1ff`). The combined Pick and stack schema writes
`0.16.1`. Both source branches used `0.16.0` for different schemas. The integration keeps the
document format from the requested branch. Merge commit `5e4f12e14` includes the cover-first
package test assertions already corrected on `dev` by `8ebc676db` for issue #9.

- `ReadLightroomCatalog` reads the catalog identity, photos, Collection links, and ordered stacks
  in one read-only SQLite transaction. Fixed queries validate the table families and columns.
- `MatchLightroomCatalogPaths` reads a File ID and original path projection from `ElementStore`.
  It uses `SourcePathKey` and keeps the result reason for unresolved Collection and stack members.
  A malformed original with a valid path still counts as a path claim.
- CMake links the reader privately to `SQLite3::SQLite3`. Older supported CMake versions expose
  this library under `SQLite::SQLite3`, so configuration supplies the equivalent target name.

**Success call chain**

```text
ReadLightroomCatalog → SQLite read transaction → validated source records
MatchLightroomCatalogPaths → ElementStore::ReadOriginalFilePaths → SourcePathKey → File IDs
```

**Failure call chain**

```text
Catalog open, schema, or query error → release SQLite statements and connection → diagnostic
Invalid source row or unresolved path → source IDs and reason → no usable File ID
```

**Executed verification**

| Behavior | Windows Release result |
| --- | --- |
| Committed WAL rows, source bytes, regular collections, and both stack scopes | All six `LightroomCatalogReaderTest` cases passed. |
| Offline path, both kinds of ambiguity, and unresolved member reasons | All four `LightroomPathMatchTest` cases passed. |
| Real catalog schema version `1504001` | The compiled reader read a copy of the source. It returned 9,416 photos, 6,903 ratings, 1,736 Picks, 89 Rejects, four regular collections, 666 Collection links, 820 folder stacks, and seven collection stacks. The copy's SHA-256 stayed the same. |
| Windows SQLite runtime | CMake placed `sqlite3.dll` in the reader test runtime directory. |
| Stack storage, lifecycle, packages, album queries, paging, and project compatibility | All 79 targeted regression cases passed after the package test correction. The combined run passed all 89 tests. |

```powershell
$env:VCVARS_USER_VERSION = '14.44.35207'
$env:TEMP = (Join-Path $PWD 'build/tmp/lightroom_phase1/compiler')
$env:TMP = $env:TEMP
$env:Path = "$(Join-Path $PWD 'vcpkg/installed/x64-windows/bin');$env:Path"
cmd /c scripts\msvc_env.cmd --build --preset win_release --parallel 4 --target LightroomCatalogReaderTest LightroomPathMatchTest
cmd /c scripts\msvc_env.cmd --build --preset win_release --parallel 4 --target PhotoStackStoreTest PhotoStackLifecycleTest AlbumStackQueryTest AlbumStackPagingTest ProjectCompatibilityTest
ctest --test-dir build/release -j 1 --output-on-failure -R '^(LightroomCatalogReaderTest|LightroomPathMatchTest|PhotoStackStoreTest|PhotoStackLifecycleTest|AlbumStackQueryTest|AlbumStackPagingTest|ProjectCompatibilityTest)\.'
```

The Release preset reused the configured build directory. Its compiler and SDK environment use
the same MSVC toolset. The compiler temporary directory must exist before the build.

The reader implementation is 428 lines. The matcher implementation is 79 lines. The path query
adds a focused read to the existing `ElementStore`. macOS build and runtime packaging remain
unverified on this Windows host. The application menu and project write start in later phases.

### Phase 2 — Store scopes and repair membership

Start from integrated Pick and stack owners. Update `database.hpp`, the `PhotoStack` mappers, and
`PhotoStackStore`. Update the Sleeve unlink and delete transaction operations. Use the current
project format owner for the metadata version and migration. Create the import identity table in
the same schema revision. Phase 3 reads the Collection identity to select the stack scope.

1. Migrate stack membership keys and assign prior stacks to Library scope in one transaction.
2. Extend create, insert, validate, cover, and move operations with scope.
3. Repair Collection membership on unlink. Repair all memberships on global File deletion.
4. Remove scoped stack rows when the Collection itself is deleted.

Call chain is project open or Sleeve write → store transaction → stack relation validation → commit.
A migration or unlink failure rolls back the same transaction and reports the reason.

Build and run `PhotoStackStoreTest` and `PhotoStackLifecycleTest`, which includes the package tests. Verify
`SameFileCanBelongToLibraryAndCollectionStacks`, `RejectsASecondStackInTheSameScope`,
`CollectionUnlinkRepairsOnlyItsStack`, and `LegacyLibraryStackKeepsMemberOrderAndCover`. Reopen
packed fixtures from supported source schemas and verify identity, order, and marks.

#### Phase 2 completion record

Implementation is based on `1031cd8e9` on `feature/lightroom-catalog-import`.

- `Database` migrates the member key and validates the existing stack rows before committing the
  schema and identity tables. A previous stack keeps its ID, saved member positions, and cover in
  Library scope. Projects from the Pick-only schema gain empty stack tables.
- `PhotoStackStore` validates the owning Collection and each direct File link, and checks for
  duplicate membership within the target scope. The import creation mode reuses an exact match and
  rejects other overlaps without reshuffling existing members. Current Library queries and actions
  select Library memberships.
- `ElementStore` uses the existing Sleeve write transaction to repair the affected Collection stack
  on unlink, repair all memberships on File deletion, or remove the deleted Collection's stacks.
  `LightroomImportIdentity` uses a text destination ID for File and Folder IDs and stack UUIDs.
  Identity rows survive the deletion of the object they identify.
- Project metadata advances to `0.19.0`, above the versions already in use by the geometry branch.
  Readers with an upper bound of `0.18.0` will reject the scoped schema. This branch accepts legacy
  metadata through `0.16.1` and the new `0.19.0` format. It keeps its existing pipeline document
  reader and packed header format.

**Success call chains**

```text
ProjectService → project metadata check → Database::InitializePhotoStackSchema
  → PhotoStackStore::ValidateAll for legacy rows → commit → load project services
PhotoStackStore write → scope, direct-link, and membership checks → stack mappers → commit
SleeveServiceImpl unlink or delete → ElementStore::WriteSync → PhotoStackStore scope repair
  → link or File removal → commit → publish Sleeve changes
```

**Failure call chains**

```text
Invalid legacy stack → migration transaction rolls back key, scope, and identity changes
  → ProjectService reports the invalid saved relation
Invalid target or same-scope import overlap → stack transaction leaves saved stacks intact
SQL failure during Sleeve unlink or deletion → write rolls back links and stack repairs
  → Sleeve restores in-memory state and reports the write failure
```

**Executed verification**

| Behavior | Windows Release result |
| --- | --- |
| Independent Library and Collection stacks for the same File | `SameFileCanBelongToLibraryAndCollectionStacks` verified cover, order, split, add, and reopen. `CollectionMembershipDoesNotDuplicateLibraryDisplayRows` verified existing Library projection. |
| Membership constraints | `RejectsASecondStackInTheSameScope` verified exact-match reuse and conflict rejection. Separate tests verified duplicate saved membership, invalid scopes, and missing links. |
| Delete and unlink | `CollectionUnlinkRepairsOnlyItsStack` verified scope isolation. File and Collection deletion tests verified repair, dissolution, and identity retention. `FailedCollectionLinkDeleteRollsBackStackRepairAndRestoresLink` exercised rollback and retry through Sleeve. |
| Packed projects | `LegacyLibraryStackKeepsMemberOrderAndCover` verified saved IDs, order, cover, rating, and Pick. Both `0.16.0` variants reopened with their marks. New scoped projects preserved stacks and identities. An invalid legacy cover rolled back the stack and identity schema. |
| Regression selection | 229 of 232 tests passed, including all 15 new tests and the 50,000-photo paging case. The three existing checkpoint serialization failures match [issue #553](https://github.com/zidage/AlcedoStudio/issues/553). The earlier GPU render-hash failure passed on the final run. See [issue #993](https://github.com/zidage/AlcedoStudio/issues/993). |
| Sleeve callers | All 52 `SleeveServiceTest` cases passed, including mounted-folder operations, batched link and unlink, and the supported project version checks. |

**Windows Release verification commands**

```powershell
$phaseTemp = Join-Path $PWD 'build/tmp/lightroom_phase2'
[void][IO.Directory]::CreateDirectory((Join-Path $phaseTemp 'compiler'))
$env:VCVARS_USER_VERSION = '14.44.35207'
$env:TEMP = Join-Path $phaseTemp 'compiler'
$env:TMP = $env:TEMP
$env:Path = "$(Join-Path $PWD 'vcpkg/installed/x64-windows/bin');$env:Path"
$phaseTargets = @(
  'PhotoStackStoreTest', 'PhotoStackLifecycleTest', 'AlbumStackQueryTest', 'AlbumStackPagingTest',
  'ProjectCompatibilityTest', 'ProjectServiceTest', 'LightroomCatalogReaderTest',
  'LightroomPathMatchTest', 'CommitGraphTest', 'EditorMiniGitMaterializerTest',
  'PipelineEditBatchTest', 'PipelineDocumentCheckpointTest'
)
cmd /c scripts\msvc_env.cmd --build --preset win_release --parallel 4 --target $phaseTargets
cmd /c scripts\msvc_env.cmd --build --preset win_release --parallel 4 --target SleeveServiceTest
$env:TEMP = $phaseTemp
$env:TMP = $env:TEMP
$phaseTests = '^(' + ($phaseTargets -join '|') + ')\.'
ctest --test-dir build/release -j 1 --output-on-failure -R $phaseTests
& .\build\release\alcedo_studio\tests\app\SleeveServiceTest_runtime\SleeveServiceTest.exe
```

Set `TEMP` and `TMP` for the test run to keep nested packed-project fixture paths within the
Windows path limit. The Release preset has Brush Mask disabled. The optional
`BrushSourceFormatBoundaryTest`, the full test suite, and macOS were outside this run.

### Phase 3 — Display and edit the stack in its active scope

Update `album_stack_query.cpp`, `AlbumBrowseService`, `PhotoStackService`, and `PhotoStackController`
on the integrated tree. Extend the album queries to select the active stack scope. Reuse the saved
stack IDs for expansion keys and existing ordered member navigation.

1. Restrict the stack join by query scope before computing visible items and counts.
2. Route Library and Collection stack commands to the scope of the selected occurrence.
3. Keep an imported Collection with zero scoped stacks flat. Check a native Collection separately.

Call chain is active Library scope → album query and command resolution → scoped stack store.
An invalid Collection or stale selection reports an error through the existing Library action path.

Build and run `AlbumStackQueryTest` and `AlbumStackPagingTest`. Verify
`UsesDifferentCoversForTheSameFileInLibraryAndCollection`,
`DoesNotShowCollectionStackOutsideItsCollection`, and
`ImportedCollectionWithoutStacksShowsIndividualPhotos`. Verify filtered counts, page boundaries,
and navigation against known File IDs.

#### Phase 3 completion record (2026-11-29)

Phase 3 is complete on Windows. Implementation is based on `6b60fa1b6` on
`feature/lightroom-catalog-import`.

- Display reads resolve the stack layout from the live Folder and its Lightroom Collection
  identity inside the match-set transaction. An imported Collection has its own layout even
  before a stack is created. Native Collections, mounted folders, and the Library use Library
  stacks.
- The layout limits the stack join before projecting covers, counts, groups, and pages.
  Position, display ranges, fragment keys, and matching member lists use that same layout.
  Whole-stack selection checks the saved stack's scope and returns its full saved order.
- Menu commands carry the clicked Album, File, and displayed stack ID to the worker. The store
  checks that the album and clicked File still exist together and validates the displayed
  membership inside the command transaction. The menu's ordered selection uses the same layout.

**Success call chains**

```text
Library view → AlbumBrowseService → ElementStore match-set transaction
  → PhotoStackStore::ReadAlbumStackScope → scoped display, paging, and navigation
Photo stack menu → PhotoStackController worker → PhotoStackService
  → PhotoStackStore validates occurrence and writes in one transaction → project save → refresh
```

**Failure call chains**

```text
Missing Album → scope lookup throws → Library reports the query or command error
Stale clicked File or membership → transaction rejects the occurrence → controller reports
  the error without saving or publishing a stack change
```

Scope resolution and write validation live in `PhotoStackStore` (743 lines). Projection remains
in `album_stack_query.cpp` (462 lines). The existing larger `ElementStore` and `LibraryModule`
forward scope and keep ownership of their existing read and presentation lifecycles.

The regression run exposed two stack fixtures that looked up a new Collection before its folder
tree row was published. The fixtures now wait for the row by persisted element ID before
continuing their original assertions. [Issue #10](https://github.com/ClearSights/AlcedoStudio/issues/10)

**Executed verification**

| Behavior | Windows Release evidence |
| --- | --- |
| Independent Library and Collection covers | `UsesDifferentCoversForTheSameFileInLibraryAndCollection` passed. |
| Scope isolation and empty layouts | `DoesNotShowCollectionStackOutsideItsCollection` and `ImportedCollectionWithoutStacksShowsIndividualPhotos` passed. Native Collection display and whole-stack navigation followed Library scope. |
| Filtered paging and navigation | `CollectionFilterPagesAndNavigationUseItsSavedMemberOrder` passed. It checked a temporary cover, counts, a page boundary, member reveal, and exact fragment order. |
| Commands and stale occurrences | `CollectionMenuCommandsUseItsOwnMembershipAndOrder`, `StaleCollectionOccurrenceReportsErrorAndLeavesLibraryStackAlone`, `MissingAlbumReportsTheInvalidScopeForDisplayAndCommands`, and `WrongScopeOccurrenceCannotModifyALiveStack` passed. |
| Large libraries | The 10,000-photo Library integration and 50,000-photo paging cases passed. |
| Regression selection | The initial run passed 142 of 144 cases. After the fixture correction, both failing cases and both scoped controller cases passed in the focused rerun. All 144 selected cases have passing evidence. |

**Windows Release verification commands**

```powershell
$phaseTemp = Join-Path $PWD 'build/tmp/lightroom_phase3'
[void][IO.Directory]::CreateDirectory((Join-Path $phaseTemp 'compiler'))
$env:VCVARS_USER_VERSION = '14.44.35207'
$env:TEMP = Join-Path $phaseTemp 'compiler'
$env:TMP = $env:TEMP
$env:Path = "$(Join-Path $PWD 'vcpkg/installed/x64-windows/bin');$env:Path"
$phaseTargets = @(
  'AlbumStackQueryTest', 'AlbumStackPagingTest', 'AlbumBrowseServiceMountTest',
  'PhotoStackStoreTest', 'PhotoStackLifecycleTest', 'PhotoStackControllerTest',
  'LibraryStackActionsTest', 'LibraryStackLayoutTest', 'LibraryPhotoStackIntegrationTest'
)
cmd /c scripts\msvc_env.cmd --build --preset win_release --parallel 4 --target $phaseTargets
$env:TEMP = $phaseTemp
$env:TMP = $env:TEMP
$env:QT_QPA_PLATFORM = 'offscreen'
$phaseTests = '^(' + ($phaseTargets -join '|') + ')\.'
ctest --test-dir build/release -j 1 --output-on-failure -R $phaseTests
```

After the fixture correction, build `PhotoStackControllerTest`, `LibraryStackActionsTest`, and
`LibraryPhotoStackIntegrationTest` with the same preset and compiler environment. Run CTest
with the same test environment and the following selection.

```powershell
$fixtureTests = 'StackCommandsAndDeletionLeaveStorageInvariantsValidAfterEveryOperation|CoverMarksAndAlbumLinkUseOnlyExplicitTargets|CollectionMenuCommandsUseItsOwnMembershipAndOrder|StaleCollectionOccurrenceReportsErrorAndLeavesLibraryStackAlone'
ctest --test-dir build/release -j 1 --output-on-failure -R $fixtureTests
```

Verification covered the C++ Library controller and display model on Windows with the offscreen
Qt platform. The full test suite, manual application interaction, and macOS were outside this run.

### Phase 4 — Apply one project import

Add the proposed service under `alcedo_studio/src/app`. Implement scoped writes in Sleeve,
`ImagePoolService` and `ImageStore`, and `PhotoStackStore`. Use the existing transaction and
cache write paths and the import identity table from Phase 2.

1. Compare source records to live destination marks, Collections, and stacks.
2. Create each eligible Collection and link its existing File IDs.
3. Apply eligible marks and verified stack members. Write their import identities with the updates.
4. Return committed counts and changed IDs. Refresh the affected owner views.

Call chain is service apply → owner validation → project write → commit → owner publication.
Test a failure after staged marks and links but before stack insertion completes. The transaction
must roll back all writes and preserve pending owner changes.

Build and run `LightroomCatalogImportTest`, `SleeveServiceTest`, and `AlbumBackendLibraryMarksTest`.
Verify `PreservesExistingRatingsPicksAndDeleteMarks`, `ImportsMatchedLinksWithoutCreatingPhotos`,
`KeepsPartialStackWithOriginalOrderAndReplacesMissingCover`,
`RepeatImportPreservesClearedRatingAndDeletedCollection`, and
`StackWriteFailureRollsBackRatingFlagCollectionAndIdentity`. Verify save and reopen through the
project package owner as part of the integration test.

#### Phase 4 completion record (2026-11-29)

Implementation is based on `ed9ba2030` on `feature/lightroom-catalog-import`.

- `LightroomCatalogImportService` reads the selected catalog once. Its review owns the source
  facts, destination write descriptions, counts, and omission details. Apply recalculates the
  proposal under the project locks and returns a revised review if the actions differ. The
  caller gives Apply exclusive access to the review until the operation returns.
- The import takes the Sleeve lock, the image pool lock, and the storage session in that order.
  The normal rating and flag paths take the pool before storage. Mount and Library writes
  release their owner lock before working with the other owner. The import keeps both locks
  through commit and cache publication.
- Pending Sleeve changes are visible through the same transaction used for planning. On success
  the import commits the folder links, photo marks, stack order and cover, and source identities
  together. The image pool publishes only the committed fields and retains its earlier dirty
  state. The returned changed IDs are available to the Library controller.
- Sleeve records the inverse of each newly created Collection edge. Its rollback removes only
  those edges and restores the parents' earlier sync flags. Existing owner objects remain live
  with their pending changes. Assigned folder IDs stay consumed.
- The store writes Lightroom member positions and covers independently. Exact same-scope stacks
  get a source identity. Other overlaps are reported. An incomplete Collection stack is omitted
  while its matched Collection links can still import.

**Success call chain**

```text
ProjectService → LightroomCatalogImportService::Inspect → catalog reader → locked proposal
Apply → Sleeve and image pool locks → storage transaction → recompute proposal
  → stage Collection rows and links, marks, scoped stacks, and identities
  → commit → update live owners → return counts and changed IDs
```

**Failure call chains**

```text
Changed proposal → roll back the pending destination read → return revised review
Failed write → roll back storage → undo newly created Collection edges → report actual error
```

**Verification**

- `LightroomCatalogImportTest` covers preservation of ratings, Picks, and Delete marks, path
  matching and Collection links without new File or Image rows, independent stack scopes and
  covers, a partial folder stack, and an omitted Collection stack. The link test saves and
  reopens the packed project and checks the imported state and identities.
- The integration tests change a live rating or stored path after inspection and require a new
  review. Repeat import preserves a rating and flag cleared locally and a Collection deleted
  locally. The rollback test requires the injected stack constraint error, checks persisted
  marks, Collections, links, stacks, and identities against their prior contents, and verifies
  that pending Sleeve and image changes remain available before retry.
- The Windows Release CTest run passed all 88 selected cases. These include eight import,
  six reader, four path matching, ten Library marks, 28 stack store, and 32 stack lifecycle
  cases. The direct Sleeve run passed all 52 cases. All eight import cases passed again after
  adding assertions on returned counts and changed IDs.
- `ElementStore` is 1,629 lines. Its new scoped methods delegate to the existing element-row and
  folder-edge operations. A future split would separate album queries from element persistence
  with their own APIs. Splitting just the import methods would separate them from the row
  operations they reuse. The test CMake file adds one registration to the existing app tests.
- Verification uses Windows Release and disposable catalogs and projects. The full suite,
  manual application interaction, and macOS were outside this run.
  Phase 5 owns the menu, dialog, Library refresh, and project-close handling.

**Windows Release verification commands**

```powershell
$phaseTemp = Join-Path $PWD 'build/tmp/lightroom_phase4'
[void][IO.Directory]::CreateDirectory((Join-Path $phaseTemp 'compiler'))
$env:VCVARS_USER_VERSION = '14.44.35207'
$env:TEMP = Join-Path $phaseTemp 'compiler'
$env:TMP = $env:TEMP
$env:Path = "$(Join-Path $PWD 'vcpkg/installed/x64-windows/bin');$env:Path"
$phaseTargets = @(
  'LightroomCatalogImportTest', 'LightroomCatalogReaderTest', 'LightroomPathMatchTest',
  'PhotoStackStoreTest', 'PhotoStackLifecycleTest', 'SleeveServiceTest', 'AlbumBackendLibraryMarksTest'
)
cmd /c scripts\msvc_env.cmd --build --preset win_release --parallel 4 --target $phaseTargets
$env:TEMP = $phaseTemp
$env:TMP = $env:TEMP
$env:QT_QPA_PLATFORM = 'offscreen'
$phaseTests = '^(' + (($phaseTargets | Where-Object { $_ -ne 'SleeveServiceTest' }) -join '|') + ')\.'
ctest --test-dir build/release -j 1 --output-on-failure -R $phaseTests
& .\build\release\alcedo_studio\tests\app\SleeveServiceTest_runtime\SleeveServiceTest.exe
```

For the last import-only run, build the `LightroomCatalogImportTest` target with the same
environment and run the following selection.

```powershell
ctest --test-dir build/release/alcedo_studio/tests/app -j 1 --output-on-failure -R '^LightroomCatalogImportTest\.'
```

### Phase 5 — Add the File menu flow

Update `TopToolbar.qml`, `AppDialogs.qml`, and the project module. Add the proposed
`LightroomCatalogImportDialog.qml` and controller. Register QML and tests in their layer's CMake
file. Add translated strings through the existing application catalog.

1. Connect the File action, picker, and project import controller.
2. Show the review before applying changes. Show the result from the committed operation.
3. Integrate operation lifetime with project close and the task indicator.
4. Check keyboard navigation, narrow-window layout, translated text, and focus return.

Call chain is the File action → picker → controller → inspection → review → write task → result.
Return to review or file selection on the relevant error. Keep the source name and destination name
visible until dismissal.

Build `alcedo_main` and run `LightroomCatalogImportControllerTest`. Verify
`CancelBeforeApplyLeavesProjectUntouched`, `ReportsActualCountsAfterCommit`, and
`WriteFailureReturnsErrorAndClearsActiveTask`. Check menu, keyboard, and dialog layout manually
in the application. Record manual confirmation separately from controller evidence.

#### Phase 5 completion record (2026-11-29)

Implementation is based on `266a96074` on `feature/lightroom-catalog-import`.

- `TopToolbar.qml` opens the native single-file picker through `AppDialogs.qml`. The modal
  review keeps the source and project names visible, shows the proposed counts and expandable
  omission details, and returns keyboard focus to File when dismissed.
- `LightroomCatalogImportController` owns the review and runs one inspection or write at a time.
  Both display in the background task registry. A confirmed write holds the existing project
  and Library interaction locks until the GUI receives its completion. The project lifecycle
  refuses save, close, and replacement during either operation. Application shutdown joins
  the worker and processes its completion before project persistence.
- The result uses the committed counts. It refreshes the Collection tree and current Library
  view in place. Show Collections selects the new group by its saved folder ID after the tree
  loads. Other result actions leave the current Library selection in place.
- A committed import marks the working project as changed. Save Project packs the result and
  clears the pending flag. The application close confirmation uses the same save path. An
  automatic save completion from another feature cannot clear the pending Lightroom flag.

**Success call chain**

```text
File menu → native picker → LightroomCatalogImportController::Inspect → project import service
  → review dialog → Apply → project transaction → mark project as changed → Library refresh
  → result dialog → Save Project → packed project
```

**Failure call chains**

```text
Read failure → finish background task → show the diagnostic → choose another catalog
Changed destination → finish write task → show the revised review → require confirmation
Write failure → rollback → finish background task → show the diagnostic → inspect again
```

**Windows desktop verification**

- The GUI test host loaded the production QML with a disposable copy of `Photos.alcd`.
  File opened the native catalog picker with its `*.lrcat` filter. The review showed
  9,407 matched photos, nine unmatched, and 30 details. Expand details kept Cancel and
  Import visible.
- Applying the reviewed changes displayed a running background task. The committed result
  showed 6,811 new ratings, 1,736 Picks, 89 Delete marks, four Collections, and 666 links.
  Show Collections opened the catalog group with its four child Collections. Save Project
  packed the disposable copy.
- A read of the saved database found 819 folder stacks and seven Collection stacks. Three of
  the Collection stacks shared members with a folder stack and kept a different cover.
  Every original nonzero rating stayed the same. The photo count stayed at 9,677 from
  review through save. A mounted folder scan had already added 120 photos to the copy before
  catalog inspection.
- Reopening the saved copy showed all four Collections and the stored photo marks. A repeat
  review showed no changes and disabled Import. Escape dismissed the review with the same
  Collection selected and returned keyboard focus to File.
- The final review focused its heading after the picker closed. Tab moved through Details,
  Cancel, and enabled Import in order. Space opened the details. The controls stayed visible
  with details expanded at 1,200 × 760. The application's minimum-size layout was untested.
- The original project kept its before-test SHA-256. The catalog kept its SHA-256 across
  the repeat and keyboard checks. The importer opens it using SQLite's read-only mode.

**Automated verification**

- All five controller cases passed. They cover cancellation, committed result counts and
  changed-project state, preservation of the current Library selection, save and close
  restrictions during a write, write failure and task completion, changed review, and an
  invalid catalog followed by a valid selection.
- The initial targeted run passed 31 of 32 cases. The lifecycle test reproduced an existing
  LUT and preset teardown-order failure. The rerun passed all 31 selected cases with that
  case excluded. [GitHub issue #1172](https://github.com/zidage/AlcedoStudio/issues/1172)
- The Qt build compiled the English and Simplified Chinese catalogs. Inspection of the
  generated Chinese catalog verified the localized menu command, picker filter, review
  heading, omission reason, and task title.
- The application host and Main edit only composition and lifecycle wiring. The new
  controller owns the import stages and worker. The separate QML dialog owns its layout
  and focus order.

```powershell
$phaseTemp = Join-Path $PWD 'build/tmp/lightroom_phase5'
[void][IO.Directory]::CreateDirectory((Join-Path $phaseTemp 'compiler'))
$env:VCVARS_USER_VERSION = '14.44.35207'
$env:TEMP = Join-Path $phaseTemp 'compiler'
$env:TMP = $env:TEMP
$env:Path = "$(Join-Path $PWD 'vcpkg/installed/x64-windows/bin');$env:Path"
$phaseTests = @(
  'LightroomCatalogImportControllerTest', 'LightroomCatalogImportTest',
  'ApplicationCloseCoordinatorTest', 'ApplicationModuleHostLifecycleTest',
  'AlbumBackendLibraryMarksTest'
)
cmd /c scripts\msvc_env.cmd --build --preset win_release --parallel 4 --target alcedo_main alcedo_studio_test_host $phaseTests
$env:TEMP = $phaseTemp
$env:TMP = $env:TEMP
$env:QT_QPA_PLATFORM = 'offscreen'
ctest --test-dir build/release/alcedo_studio/tests/ui -j 1 --output-on-failure -R '^LightroomCatalogImportControllerTest\.'
ctest --test-dir build/release -j 1 --output-on-failure -R ('^(' + ($phaseTests -join '|') + ')\.') -E 'ApplicationModuleHostConstructsAndDestroysModulesInDependencyOrder'
```

The full suite and macOS were outside this run.

## Verification commands

Use these Windows commands in PowerShell from the repository root. Run each phase's targets as
they become available. Use the existing MSVC environment script and the configured Qt path.

```powershell
Set-Location (git rev-parse --show-toplevel)
cmd /c scripts\msvc_env.cmd --build --preset win_debug --parallel 4 --target LightroomCatalogReaderTest LightroomPathMatchTest
cmd /c scripts\msvc_env.cmd --build --preset win_debug --parallel 4 --target PhotoStackStoreTest PhotoStackLifecycleTest AlbumStackQueryTest AlbumStackPagingTest
cmd /c scripts\msvc_env.cmd --build --preset win_debug --parallel 4 --target LightroomCatalogImportTest SleeveServiceTest AlbumBackendLibraryMarksTest
cmd /c scripts\msvc_env.cmd --build --preset win_debug --parallel 4 --target alcedo_main LightroomCatalogImportControllerTest
$env:Path = "$PWD\build\debug\vcpkg_installed\x64-windows\debug\bin;$env:Path"
ctest --test-dir build/debug --output-on-failure -R 'Lightroom|PhotoStack|AlbumStack|SleeveService|AlbumBackendLibraryMarks'
```

On macOS, configure `macos_debug` with `-DALCEDO_BUILD_TESTS=ON`. Build the same phase targets
with `cmake --build --preset macos_debug --target <targets>`. Run the same `ctest -R` selection
against `build/macos-debug`. Verify the packaged SQLite dependency on Windows and macOS.

Use a disposable copy of a representative project for the manual acceptance run. Confirm that
all four regular Collections and all seven Collection stacks appear. Confirm 819 Library stacks
for the observed input with no preexisting stack conflicts. Save and reopen the copy. Confirm one
photo with different covers in the two scopes and count unchanged protected Alcedo ratings.

For each phase, record the revision, implementation files, primary call chains, targeted commands
and results, and any verification still due. Record evidence under `build/tmp/` during the work.
