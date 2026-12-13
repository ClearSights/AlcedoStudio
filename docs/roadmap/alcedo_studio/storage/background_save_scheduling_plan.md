# Background project save scheduling

- Draft dated 2026-12-11.
- Implementation status as of 2026-12-12. BS1 through BS6 are complete.
- Source audit at upstream `main` revision `e75eb6b56a73ddfdde6ba36cf420a8131eae90ee`.
- Parent [development roadmap](../../README.md).

## Goal and scope

Show a new star rating immediately. Keep Library navigation responsive while Alcedo records
the change and refreshes the portable `.alcd` file. Publish one package for a group of edits.

Use the same writer for edits that already request a package save and for committed editor
checkpoints. Keep **Save Project**, project switch, and a normal close as immediate save points.
Preserve the existing close preparation and editor checkpoint rules. The scope for this plan is
the save schedule and the work needed to make that schedule safe. Snapshot compression and
quit-time optimization are separate work.

## Current implementation

| Entry point | Behavior on the audited revision |
| --- | --- |
| [Library rating dispatch](../../../../alcedo_studio/src/ui/alcedo_main/album_backend/library_mutation_operations.cpp) and [ImageController](../../../../alcedo_studio/src/ui/alcedo_main/album_backend/image_controller.cpp) | A single rating updates DuckDB and rewrites the package before the UI call returns. Multi-photo ratings use an existing worker entry point. That worker also waits for a package write. |
| [ProjectHandler](../../../../alcedo_studio/src/ui/alcedo_main/album_backend/project_handler.cpp) and [ProjectModule](../../../../alcedo_studio/src/ui/alcedo_main/album_backend/project_module.cpp) | Save Project packages the database inline. A loader can save the departing project. Worker jobs share the handler's package mutex. Lifecycle code finalizes the editor before saving. |
| [WorkspaceRouter](../../../../alcedo_studio/src/ui/alcedo_main/album_backend/workspace_router.cpp) and [editor checkpoint store](../../../../alcedo_studio/src/ui/alcedo_main/album_backend/editor_session_checkpoint_store.cpp) | Editor → Library requests an editor checkpoint. The checkpoint writes edit history to working DuckDB on a worker. The route has no package write. |
| [Folder actions](../../../../alcedo_studio/src/ui/alcedo_main/album_backend/folder_controller.cpp), [import completion](../../../../alcedo_studio/src/ui/alcedo_main/album_backend/import_export.cpp), and [mount scans](../../../../alcedo_studio/src/ui/alcedo_main/album_backend/mount_scan_coordinator.cpp) | Folder actions can save inline. Import and mount workers can also request package saves. Image details, adjustment paste, and semantic results have their own call sites. |
| [StorageMaintenance](../../../../alcedo_studio/src/storage/store/storage_maintenance.cpp) and [package backend](../../../../alcedo_studio/src/app/project_package_backend.cpp) | Storage holds its connection lock while it builds a consistent DuckDB copy. The backend writes the portable package and replaces it under the existing cross-process lock. Maintenance uses checked replacement. |

The existing [rating tests](../../../../alcedo_studio/tests/ui/album_backend_rating_test.cpp)
cover stored ratings and worker completion. The [package tests](../../../../alcedo_studio/tests/app/project_package_backend_test.cpp)
cover package replacement and retry after a failed snapshot. The audited revision has no timed
package writer or project-wide replay journal.

## Save timing

Use **2 seconds of quiet** and a **15-second maximum wait** as the proposed defaults. A
*durable edit* is a change whose owner has committed it to working DuckDB and flushed its
local replay record. Measure both timers from durable edits with a monotonic clock.

- The first durable edit opens a pending group. It sets both deadlines.
- Each later durable edit in that group moves the quiet deadline. The maximum deadline stays
  at 15 seconds from the first edit.
- The earlier deadline makes the group ready. The writer takes it when the writer is free.
  The 15 seconds apply to the start of a save. The package becomes current after publication.
- Durable edits that arrive after the writer takes a group open or join the next group.
  Both timers for that group run during the current save. If its deadline has passed when the
  current save finishes, start it immediately.
- Explicit publication bypasses the timers. It waits for earlier accepted work and the
  relevant editor checkpoint. It then joins the same writer queue.
- A timed save failure keeps the pending work and shows a persistent error with **Retry**.
  Suspend timed attempts until **Retry** or **Save Project** requests publication.

The Library model shows the requested rating while the write is pending. Use the loaded
model to accept GUI input. Resolve any required storage reads on the rating worker.
Acknowledge the rating after the local durable edit. Show package completion after
replacement succeeds. A copy of the `.alcd` made while edits are pending contains the last
published state.

Use the existing project and Background Tasks surfaces for pending, saving, and failed
states. Use one project save entry for a group. Keep rating shortcuts available during
publication. Keep the existing action components, keyboard focus, localized labels, and
accessible names. An error must remain readable in the narrow layout.

### Benchmark basis

The Release prototype at `d9d2629fb` ran three trials per setting on copies of a
9,685-photo project. Each trial submitted 30 ratings at intervals of 0.65 to 3.1 seconds.
The median interval was about 1.05 seconds. Mount scans were disabled. Each reopened
package contained all trial ratings.

| Quiet / maximum with current compression | Autosaves per run, median | Process writes per run, median | Rating acknowledgement, p95 | Rating to portable file, p95 |
| --- | ---: | ---: | ---: | ---: |
| 400 ms / 3 s | 18 | 7,775 MiB | 1,109 ms | 4.35 s |
| 2 s / 15 s | 4 | 1,728 MiB | 530 ms | 16.51 s |

With the longer timing, the last rating reached the portable file in 3.81 seconds median.
The benchmark supports the longer schedule with the current snapshot codec. The values are
prototype measurements on one machine. Repeat the comparison on the implementation branch.

## Owners and ordering

| Owner | Responsibility |
| --- | --- |
| Mutation owners | Validate IDs and values. Commit through the existing storage owner. Route GUI ratings through a serial worker. Acknowledge durable completion on the Qt thread. Restore the last committed star value after a failed write when no later value is pending. |
| Proposed `ProjectRecoveryStore` | Own the exact verified base, typed replay records, and the package checksum and journal offset. Pin the base on the loader before admitting edits. Replay only the suffix after the matching publication. |
| Proposed `ProjectPackageWriter` | Run one joined worker per entered project. Own the request queue, both deadlines, and the staged package files. Return the failed step and error through the request's completion callback. |
| `StorageMaintenance` and `ProjectPackageService` | Capture one immutable DuckDB copy under the existing storage lock. Use that copy to produce the package metadata. Release the storage lock before streaming the package. Publish with the current replacement API. |
| `ProjectHandler`, `ProjectModule`, and lifecycle coordinators | Own runtime lifetime and explicit save barriers. Drain admitted work before switch or close. Retain the open project for Retry or Keep Project Open after a failed final save. |
| Automation handlers | Preserve method names and result fields. Keep the existing single-photo `library.rate` reply and multi-photo task completion boundaries. Use queued completions for commands that wait for a package write. |

The writer takes a group under its queue lock and releases that lock before capture. The
recovery owner serializes mutation and capture long enough to bind the journal offset to
the database copy. Package streaming uses that copy without holding the live database lock.
A captured package can contain an edit that arrived after the writer took its group. The
later group retains its own deadlines and completion.

Exercise this ordering through the production writer. Pause publication A after capture.
Commit edit B on the mutation worker and let B's deadline pass. Finish A. Verify that A
contains its captured offset, that B starts immediately, and that B appears when its
package reopens. Also exercise B arriving before A obtains its storage lock. Verify that
A's completion leaves B's group scheduled even when A's capture includes B.

### Failure and recovery

Keep a private copy of the exact older package while edits are pending. Use the current
package checksum and project UUID to identify it. Keep the base immutable. Store compact
versioned replay records with stable IDs and committed values. Reuse each owner's existing
representations for edit history, mask assets, and imported entries. Store new asset bytes
when replay requires them.

If a journal flush fails after the database write, keep the failed record in order.
Suspend later commits and package capture until retry flushes that record. Acknowledge
it only after the flush succeeds. Keep the rating pending while the UI reports the journal
error. Preserve the last published package.

Record the prepared package checksum and captured journal offset before replacement.
Mark that publication complete after replacement succeeds. On reopen, verify the package
against both records. This covers a crash between replacement and the local completion
record. Resume from the matched offset and apply the exact remaining records. Reject a
damaged journal or base with an actionable error.

Keep ordinary concurrent saves last-writer-wins. If crash recovery finds a different
external package and pending local edits, ask which copy to open and preserve both.
Project Maintenance keeps its checked replacement and verified backup. Unpublished
local records survive a recoverable write failure. A failed final save keeps the project
open and offers **Retry** and **Keep Project Open**.

### Call chains

```text
Rating input → pending model value → serial rating commit → durable replay append
  → rating acknowledgement → timed request → snapshot → package replacement

Save Project or normal project leave → settle accepted work and editor checkpoint
  → immediate request → publication result → report save or complete leave

Snapshot or replacement fails → preserve pending journal and available package
  → report the failed step → Retry → capture and publish through the same writer
```

## Implementation phases

Before each phase, read `AGENTS.md` and all applicable skills again. Recheck the source
calls when applying work from the earlier prototype. The phase estimates count code, tests,
build registration, and documentation.

| Phase | Result | Modules | Depends on | Expected changed lines | Status |
| --- | --- | --- | --- | ---: | --- |
| BS1 | One package writer and asynchronous explicit save | App, project lifecycle, package service, automation | Audited main | 1,500–1,850 | Complete |
| BS2 | Exact recovery base and durable replay infrastructure | App, loader, package backend | BS1 | 1,600–1,950 | Complete |
| BS3 | Replayable Library operations and responsive rating input | Library, image pool, image and folder stores | BS2 | 1,300–1,800 | Complete |
| BS4 | Replayable editor checkpoints and assets | Editor, pipeline history, mask storage | BS2 | 750–1,200 | Complete |
| BS5 | Replayable import, mount, and semantic work | Import, mounts, semantic results | BS2–BS4 | 1,300–1,850 | Complete |
| BS6 | Timed publication and paced verification | Writer, project status, rating and lifecycle tests | BS1–BS5 | 1,200–1,750 | Complete |

BS1–BS5 preserve each route's immediate publication or checkpoint behavior while the
durability paths are added. Enable timed publication only after each affected mutation
has a replay path. Keep each phase independently testable.

### BS1 — One package writer

**Work and result.** Add the proposed `app/project_package_writer.cpp` and
`include/app/project_package_writer.hpp`. Register them in the existing app target.
Let `ProjectHandler` own the writer for each entered runtime.

1. Route explicit saves, outgoing project saves, and worker save jobs through that writer.
2. Use the existing snapshot and replacement APIs. Report errors at the failed step.
3. Post explicit results back to `ProjectModule` and the automation caller.
4. Drain and join the writer before releasing the runtime. Preserve preview-only behavior
   and Maintenance checked replacement.

**Evidence.** Add `ConcurrentSaveRequestsPublishInSubmissionOrder` and
`FailedFinalSaveKeepsProjectAvailableForRetry`. Verify that explicit save waits for the
editor checkpoint. Hold the runtime while a save runs and prove its completion reaches
the original caller. Use the BS1 build and test targets below.

#### BS1 completion record (2026-12-12)

Implemented on `542f04034` from the upstream source revision above. This phase changes the
package and metadata services, the project lifecycle and Maintenance controllers, the existing
QML close dialogs, and the automation command handlers. The implementation and tests change
1,687 lines across 34 files. The standalone writer holds the queue and performs capture and
publication. The existing application host only wires the editor and Library work owners.

- One joined writer handles the runtime's immediate package requests in submission order.
  The database copy and its metadata are staged inside the locked workspace so a concurrent
  abandoned-workspace sweep cannot remove either while publication is in progress. Metadata
  row counts and ID ranges are read from the staged database. Streaming runs after the live
  database lock is released.
- Explicit Save waits for the editor checkpoint and already accepted Library writes. Project
  switch also waits for the departing mount worker before requesting publication. Final close
  preserves queued work and joins the writer before runtime retirement releases the workspace.
  Preview close leaves the package bytes unchanged. Maintenance retains checked replacement.

```text
Save Project or project.save
  → ProjectModule waits for the editor checkpoint and accepted Library writes
  → ProjectHandler queues ProjectPackageWriter
  → StorageMaintenance captures DuckDB and ProjectPackageService replaces the package
  → ProjectModule posts the result to the original Qt or automation caller

Project close or session.shutdown
  → ApplicationCloseCoordinator settles the editor and stops the mount worker
  → ProjectModule requests the final save through the writer
  → success permits runtime retirement or the shutdown reply

Capture or replacement failure
  → writer reports the failed step and error without replacing the previous package
  → failed switch or close keeps the project available and resumes mount scans
  → Retry publishes the pending data before retirement
```

| Behavior | Executed test |
| --- | --- |
| Requests publish in order and the result reopens with both writes | `ConcurrentSaveRequestsPublishInSubmissionOrder` |
| A locked package retains its bytes and a retry persists the pending edit | `FailedPublicationPreservesPackageAndAllowsRetry`, `FailedFinalSaveKeepsProjectAvailableForRetry` |
| Explicit Save waits for previously accepted work | `SaveWaitsForThePendingEditorCheckpoint`, `SaveWaitsForAnAcceptedLibraryWrite` |
| A failed switch keeps the entered project and a preview close leaves the package unchanged | `FailedDepartingSaveKeepsTheEnteredProject`, `PreviewCloseLeavesPackageBytesUnchanged` |
| Maintenance detects a newer package before replacing it | `ConflictingMarkSaveRequiresConfirmationToReloadNewerSave` |
| Save and shutdown deliver publication errors to the requesting automation caller | `SaveAndShutdownReportPublicationFailureAndKeepProject` |

The Windows Release build and targeted CTest runs used the existing build directory.

```powershell
cmd /c scripts\msvc_env.cmd --preset win_release -DALCEDO_BUILD_TESTS=ON -DALCEDO_BUILD_UI_TESTS=ON -DALCEDO_REQUIRE_UPDATE_KEY=OFF
$storage = @('ProjectPackageWriterTest', 'ProjectPackageBackendTest', 'StorageMaintenanceTest')
$integration = @('ProjectModuleTest', 'ApplicationCloseCoordinatorTest', 'AutomationHeadlessSessionTest', 'AutomationProjectCommandsTest', 'AlbumBackendProjectTest', 'ProjectMaintenanceControllerTest', 'AlbumBackendFolderTest', 'AlbumBackendImageDeleteTest', 'AlbumBackendImportTest')
cmd /c scripts\msvc_env.cmd --build --preset win_release --parallel 6 --target $storage
cmd /c scripts\msvc_env.cmd --build --preset win_release --parallel 6 --target $integration
$storageTests = '^(ProjectPackageWriterTest|ProjectPackageBackendTest|StorageMaintenanceTest)\.'
$integrationTests = '^(ProjectModuleTest|ApplicationCloseCoordinatorTest|AutomationHeadlessSessionTest|AutomationProjectCommandsTest|AlbumBackendProjectTest|ProjectMaintenanceControllerTest)\.|(RenameAndMove_PersistAfterProjectReopen|AddToAlbumSurvivesReload|ImportIntoSubfolder_PersistsAcrossFreshProjectLoad)$'
ctest --test-dir build/release -N -R $storageTests
ctest --test-dir build/release -N -R $integrationTests
ctest --test-dir build/release --output-on-failure --timeout 180 -R $storageTests
ctest --test-dir build/release --output-on-failure --timeout 180 -R $integrationTests
ctest --test-dir build/release --output-on-failure --timeout 180 -R '^AutomationHeadlessSessionTest\.'
```

Storage, backend, and writer tests passed 16 of 16. The integration selection passed 88 of 91
across the initial run and the successful 7-of-7 headless rerun. Three `AlbumBackendProjectTest`
cases require an optional external packed project and were skipped to keep the run on test
fixtures. The storage run used a shorter `TEMP` and `TMP` path inside `build/tmp` to fit a deeply
nested fixture under the Windows path limit. Build and test logs were collected under
`build/tmp/background_save_scheduling/bs1/` during verification.

The existing Release dependencies required the installed CUDA runtime DLL at link staging.
The app and the headless startup check continued to use Vulkan. The reused build directory
also contained three obsolete Vulkan shader groups excluded from the current Ninja graph.
After removing those build artifacts, the Vulkan check passed. The headless suite reran
outside the filesystem sandbox because the child process needs to create a Windows named pipe.

The storage boundary and thread checks passed, and Qt parsed the three changed QML files.
Interactive UI verification was skipped by request. The paced rating benchmark belongs to BS6.

### BS2 — Exact base and durable replay

**Work and result.** Add the proposed `app/project_recovery_store.cpp` and
`include/app/project_recovery_store.hpp`. Let the loader pin and unpack the same verified
package. Let the package service report the checksum before replacement.

1. Create the per-user recovery entry and lock its active owner.
2. Add length, checksum, type, and version validation to each replay record.
3. Flush a record before acknowledging its edit. Capture the exact durable journal offset.
4. Compare the prepared and published records when reopening a project.
5. Offer recovery choices in the project launch flow when the on-disk package differs.
   Preserve the saved package and the recoverable work.

**Evidence.** Add `CrashAfterReplacementReplaysOnlyUnpublishedRecords`,
`RecoveryConflictKeepsExternalAndLocalWorkAvailable`, and
`JournalFlushFailureStopsCaptureUntilRetry`. Crash a child process at a real write boundary
and verify the recovered state in a new process. Use the BS2 targets below.

#### BS2 completion record (2026-12-12)

Implemented from BS1 revision `06bf2aa61`. `ProjectRecoveryStore` owns the local journal,
the active session lock, and the prepared and published checksum records. The loader copies the
package into a locked staging directory and unpacks and verifies those bytes before retaining
them as the immutable base. Sessions on the same checksum share that base. The store drops an
abandoned empty entry and removes its base when the last reference is gone.

The implementation, tests, and dialog guidance change 2,013 lines across 27 files. The existing
package backend exposes the pre-replacement checksum and owns exclusive package creation. The
separate store and loader own recovery record parsing, replay, and the lifetime of retained bases.

- The first record type carries a stable image ID and its committed rating. The store validates
  the record and flushes it to disk before returning success. A failed durable append keeps the
  pending bytes and blocks later journaled mutations and capture until retry.
- The writer captures the live database and the exact durable journal offset under the same
  recovery lock. It records the staged checksum and offset before replacement. On restart it
  checks the verified disk checksum against both prepared and published records before replay.
- A recovery conflict offers **Open Saved Project** and **Recover as Copy**. A recovered copy
  uses the pinned base and requires an unused `.alcd` destination. The original package stays
  available. A damaged journal reports an error and remains on disk if the user opens the saved
  package.

```text
Journaled edit → storage owner commits → local record write and durable flush → acknowledgement

Save → writer captures database and journal offset → writes prepared checksum and offset
  → replaces the package → records the published pair

Open after a process crash → verify the package → match its checksum → replay the journal suffix
  → enter the recovered runtime

Open with a differing package → offer saved package or separate recovery copy
  → replay the pinned base into a new package → verify the copy before retiring its local entry
```

| Behavior | Target and test |
| --- | --- |
| A crash after replacement replays only the journal suffix. A fresh child process verifies both ratings. | `ProjectRecoveryStoreTest.CrashAfterReplacementReplaysOnlyUnpublishedRecords` |
| A crash before replacement retains the earlier published offset. An interrupted append keeps earlier complete records. | `ProjectRecoveryStoreTest.PreparedPackageBeforeReplaceKeepsPublishedOffset`, `InterruptedAppendLeavesEarlierEditsRecoverable` |
| A journal I/O failure after the database update blocks capture and later journaled commits until retry. | `ProjectRecoveryStoreTest.JournalFlushFailureStopsCaptureUntilRetry` |
| Damage preserves local files and leaves the saved package available. Active sessions retain their lock. | `ProjectRecoveryStoreTest.DamagedJournalOffersSavedPackageAndPreservesLocalFiles`, `ActiveOwnerIsNotOfferedForRecovery` |
| An unused base is freed after its last abandoned empty entry retires. | `ProjectRecoveryStoreTest.AbandonedEmptyEntriesKeepTheBaseOnlyWhileItIsReferenced` |
| Both versions remain available, and the recovered rating is present when the copy reopens. | `ProjectLaunchCoordinatorTest.RecoveryConflictKeepsExternalAndLocalWorkAvailable` |
| A file created at the recovery destination after preparation survives the attempted publication. | `ProjectPackageBackendTest.CheckedCreationKeepsPackageThatAppearsAfterPreparation` |

```powershell
cmd /c scripts\msvc_env.cmd --build --preset win_release --parallel 6 --target ProjectRecoveryStoreTest ProjectPackageBackendTest ProjectPackageWriterTest ProjectLaunchCoordinatorTest ProjectModuleTest ApplicationCloseCoordinatorTest ProjectMaintenanceControllerTest AlbumBackendProjectTest AutomationProjectCommandsTest alcedo_main
$storage = '^(ProjectRecoveryStoreTest|ProjectPackageBackendTest|ProjectPackageWriterTest)\.'
$integration = '^(ProjectLaunchCoordinatorTest|ProjectModuleTest|ApplicationCloseCoordinatorTest|ProjectMaintenanceControllerTest|AlbumBackendProjectTest|AutomationProjectCommandsTest)\.'
ctest --test-dir build/release -N -R $storage
ctest --test-dir build/release -N -R $integration
ctest --test-dir build/release --output-on-failure --timeout 180 -R $storage
ctest --test-dir build/release --output-on-failure --timeout 180 -R $integration
```

The Windows Release application built successfully. Storage tests passed 17 of 17. The 85-case
integration selection passed 82 and skipped the three optional external-catalog cases. The
integration run used normal Windows filesystem access after the sandbox denied the rename into
the per-user recovery store. The tests used fixture projects and a short `TEMP` and `TMP` path
inside `build/tmp`. Logs were collected under `build/tmp/background_save_scheduling/bs2/`.

The storage boundary and thread checks passed. Qt parsed and compiled the recovery dialog.
Interactive UI verification was skipped by request. BS3 connects Library actions to the journal.
The paced rating benchmark belongs to BS6.

### BS3 — Library mutation owners

**Work and result.** Update `ImageController`, `LibraryMutationOperations`, and existing
image, folder, and deletion owners. Use one serial rating worker for single and batch
GUI actions. Keep package completion for commands that depend on it.

1. Commit a rating and its searchable value in one storage transaction.
2. Record the committed targets and values through the recovery owner.
3. Apply the newest admitted rating to the loaded model on the Qt thread.
4. Use owner-specific replay records for marks, image details, links, folder changes, and
   removal. Record only successful changes.
5. On storage failure, restore the last committed rating if there is no later pending edit.

**Evidence.** Add `FailedEarlierRatingKeepsLaterPendingValue`,
`RecoveredRatingMatchesStoredSearchValue`, and
`ReplayPreservesFolderLinksAndRemovals`. Reopen the package after explicit publication
and read the changed values through the storage owners. Use the BS3 targets below.

#### BS3 completion record (2026-12-12)

Implemented from BS2 revision `f8494cf2f`. The Library shows the newest admitted rating
from the loaded model while a single worker updates the image and its searchable rating.
The notification that reconciles the displayed value returns to the Qt thread after the
journal write. The package writer takes the immediate publication request separately, so
the rating worker can process the next request while publication runs. Automation keeps the
single-photo reply and multi-photo task completion tied to the package result.

The implementation and tests change 1,819 lines across 39 files. The existing ImageController
owns rating admission and Qt feedback. Library mutation and recovery code owns validation,
storage updates, and replay. The image and annotation stores update their data and derived
search fields through their existing storage locks.

Recovery records now also cover color and delete marks, captions, rating reasons, album
links, folder edits, and catalog removal. Each record identifies the committed targets.
Folder creation preserves the allocated ID, including gaps in the ID sequence. Catalog
removal replays through the retained-reference rules and leaves source files intact.
The journal reader checks variable-length frame boundaries and continues to read the earlier
rating frames. A failed journal flush keeps the database value visible and blocks later
journaled writes and capture until Save Project retries the pending record.

```text
Library rating → display admitted value → serial worker validates and writes image and search rating
  → flush recovery record → reconcile the model on Qt → queue immediate package publication
  → finish the task or answer the automation request

Earlier storage failure → keep the later admitted value → restore the last database value
  if the final pending request fails

Reopen after a crash → verify package and journal offset → replay through Library owners
  → read ratings and membership from the recovered database
```

| Behavior | Target and test |
| --- | --- |
| A failed earlier rating leaves a later admitted value visible and the later value reopens from the package | `AlbumBackendRatingTest.FailedEarlierRatingKeepsLaterPendingValue` |
| A failed journal write preserves the displayed database value until Save Project retries | `AlbumBackendRatingTest.JournalWriteFailureKeepsTheRatingUntilExplicitSaveRetries` |
| The recovered rating matches the search column, and the marks, caption, and rating reason survive process termination | `ProjectRecoveryStoreTest.RecoveredRatingMatchesStoredSearchValue` |
| Replay preserves stable folder IDs, renamed and moved albums, links, and removals | `ProjectRecoveryStoreTest.ReplayPreservesFolderLinksAndRemovals` |
| Replaying catalog removal leaves the source photo bytes intact | `ProjectRecoveryStoreTest.ReplayOfRemovalDoesNotTouchSourceFiles` |
| Automation sees the expected ratings in the portable package immediately after the single reply or batch task finishes | `AutomationLibraryCommandsTest.SingleReplyAndBatchTaskWaitForThePackedRatings` |

```powershell
$storageTargets = @('ProjectRecoveryStoreTest', 'ProjectPackageBackendTest', 'ProjectPackageWriterTest')
$libraryTargets = @('AlbumBackendRatingTest', 'AlbumBackendLibraryMarksTest', 'AlbumBackendImageDetailsTest', 'AlbumBackendImageDeleteTest', 'AlbumBackendFolderTest', 'LibraryMutationOperationsTest', 'AutomationLibraryCommandsTest', 'AutomationHeadlessSessionTest', 'AutomationLibraryE2ETest')
cmd /c scripts\msvc_env.cmd --build --preset win_release --parallel 6 --target $storageTargets
cmd /c scripts\msvc_env.cmd --build --preset win_release --parallel 4 --target $libraryTargets
$storageTests = '^(ProjectRecoveryStoreTest|ProjectPackageBackendTest|ProjectPackageWriterTest)\.'
$libraryTests = '^(AlbumBackendRatingTest|AlbumBackendLibraryMarksTest|AlbumBackendImageDetailsTest|AlbumBackendImageDeleteTest|AlbumBackendFolderTest|LibraryMutationOperationsTest|AutomationLibraryCommandsTest|AutomationHeadlessSessionTest)\.|^AutomationLibraryE2ETest\..*\.(RatingPersistsAfterReopen|RatingOutsideRangeIsRejected|ColorLabelsAndDeleteMarkChangeAndFilterTheList)$'
ctest --test-dir build/release -N -R $storageTests
ctest --test-dir build/release -N -R $libraryTests
ctest --test-dir build/release --output-on-failure --timeout 200 -R $storageTests
ctest --test-dir build/release --output-on-failure --timeout 300 -R $libraryTests
```

The Windows Release build succeeded. Storage, package, and writer tests passed 20 of 20.
The 95-case Library and automation selection passed 91. Four image details and deletion cases
skipped because the `raw/airplane` fixtures were missing. All seven headless session tests and
the three selected CLI cases passed. The Library selection used normal Windows access for the
per-user recovery directory and local named pipes. The runs used temporary projects and a short
`TEMP` and `TMP` path under `build/tmp`. Logs were collected under
`build/tmp/background_save_scheduling/bs3/`.

The storage boundary, thread, and QML syntax checks passed. Interactive UI verification was
skipped by request. The paced rating benchmark belongs to BS6.

### BS4 — Editor checkpoints

**Work and result.** Update the editor checkpoint store and its pipeline and mask asset
owners. Keep normal slider input on the editor session path.

1. Record immutable edit history and referenced mask changes at the checkpoint boundary.
2. Preserve all reachable Versions and history on replay.
3. Complete the editor checkpoint when the live database and local replay record agree.
4. Keep Editor → Library and Editor Ctrl+S as editor checkpoints. Let BS6 schedule the
   portable refresh after a successful durable checkpoint.

**Evidence.** Add `EditorCheckpointRecoversHistoryAndMaskAssets` and
`FailedCheckpointPreventsExplicitSaveCompletion`. Verify history and assets after reopen.
Use the BS4 targets below.

#### BS4 completion record (2026-12-12)

Implemented from BS3 revision `cbb928426`. The editor keeps its per-image journals in
the project's private recovery directory. A checkpoint writes to working DuckDB and
flushes a replay record containing the resulting image state, all Version refs, and the
immutable commits and attribution absent from the stored history. The project recovery
lock orders this work with package capture. The editor discards only the journal prefix
covered by a successful checkpoint. It installs the remaining journal with an atomic file
replacement so a crash during cleanup preserves newer edits.
Direct Version writes and Library adjustment transfers use the same recovery record.

The mask owner records each new content-addressed raster with its descriptor and
compressed pixels before an edit can refer to it. On reopen, the loader applies the
unpublished project records and then replays any remaining editor journal suffix against
the recovered history. A verified package can already contain part of that journal.
Recovering into a copy leaves the original journal available. If a replay append fails
after DuckDB commits, the checkpoint returns an error, retains the editor journal, and
blocks package capture until the pending record is flushed. An explicit Save reports the
checkpoint error and leaves the previous `.alcd` available.

```text
Editor Ctrl+S or Editor → Library → capture the working history → checkpoint worker
  → DuckDB commit → local replay append → remove the covered editor journal prefix

Project reopen → verify the package and journal offset → replay project records
  → replay the remaining editor journal → commit and flush the recovered checkpoint

Append error → retain the pending record and editor journal → fail the explicit Save
  → Retry flushes the pending record → checkpoint can complete
```

| Verification | Test |
| --- | --- |
| Both Version heads, immutable commits, and exact mask pixels survive recovery and a second reopen from the republished `.alcd`. | `EditorCheckpointRecoversHistoryAndMaskAssets` |
| Reopen replays editor history with or without a prefix already in the saved package. | `UnfinishedEditorJournalReplaysAfterTheStoredPrefix` |
| A failed append preserves the editor journal and prevents package capture until retry. | `FailedProjectAppendPreservesEditorJournalUntilRetry` |
| A failed journal replacement preserves the live records and allows cleanup to be retried with later edits intact. | `FailedEditorJournalReplacementKeepsEditsAfterTheCheckpoint` |
| Explicit Save reports the editor checkpoint failure and preserves the previous package bytes. | `FailedCheckpointPreventsExplicitSaveCompletion` |

```powershell
$storageTargets = @('ProjectRecoveryStoreTest', 'EditorMiniGitMaterializerTest', 'EditorSaveCheckpointServiceTest', 'EditorSessionCheckpointStoreTest', 'ProjectPackageWriterTest', 'PipelineMapperTest', 'MaskAssetStoreTest', 'CommitGraphTest', 'EditorSessionHistoryPortTest')
$projectTargets = @('ApplicationCloseCoordinatorTest', 'AlbumBackendProjectTest')
cmd /c scripts\msvc_env.cmd --build --preset win_release --parallel 4 --target $storageTargets $projectTargets
$storageTests = '^(ProjectRecoveryStoreTest|EditorMiniGitMaterializerTest|EditorSaveCheckpointServiceTest|EditorSessionCheckpointStoreTest|ProjectPackageWriterTest|PipelineMapperTest|MaskAssetStoreTest|CommitGraphTest|EditorSessionHistoryPortTest)\.'
$projectTests = '^(ApplicationCloseCoordinatorTest|AlbumBackendProjectTest)\.'
ctest --test-dir build/release -N -R $storageTests
ctest --test-dir build/release -N -R $projectTests
ctest --test-dir build/release --output-on-failure --timeout 200 -R $storageTests
ctest --test-dir build/release --output-on-failure --timeout 200 --parallel 1 -R $projectTests
```

The Windows Release targets built successfully. All five BS4 regression tests passed.
Storage and editor suites passed 294 of 295. `CheckoutAndPasteHashesAreUnchanged` reproduced
the [previously documented paste hash mismatch](../raw-processing/dcp_camera_profile_plan.md)
tracked by #555. Project lifecycle suites passed 52 of 55. The three external-catalog cases
skipped because `ALCEDO_TEST_PACKED_PROJECT_PATH` was unset. The lifecycle tests used
offscreen C++ controllers and normal Windows access to their per-user recovery directories.
The storage boundary and thread checks passed. Interactive UI verification was skipped by
request. Timed publication and the paced catalog benchmark belong to BS6.

The phase changed 23 source, build, and test files with 878 insertions and 106 deletions.

### BS5 — Import, mounts, and semantic results

**Work and result.** Update import/export, folder mount, mount scan, and semantic completion
owners. Keep scans and imports on their current executors.

1. Record committed import and mount changes with the IDs assigned by their owners.
2. Wait for any import work that is between creating editor roots and linking photos
   before capturing a package.
3. Include semantic results after their storage operation succeeds.
4. Keep Project Maintenance on its verified backup and checked package replacement path.
   Make it wait for the writer before reading or replacing the package.

**Evidence.** Add `ImportInProgressDefersPackageCapture`,
`RecoveredMountKeepsAssignedPhotoIds`, and `RecoveredSemanticResultsMatchCommittedRows`.
Exercise a failing producer and verify that replay does not claim its incomplete work.
Use the BS5 targets below.

#### BS5 completion record (2026-12-12)

Implemented from BS4 revision `832b00faa`. The import submission worker starts a
project recovery lease before it creates placeholders or editor roots. The import log
carries that lease to the existing finalizer. Package preparation and capture wait for
admitted imports and exclude new ones until the snapshot is ready. Import admission
resumes before package streaming begins. A rejected source leaves no successful
photo entry in the replay journal. A journal flush error keeps its pending record for
Retry. A storage failure that leaves an import incomplete prevents package capture.

The import record keeps the IDs for the photo, its Library element, the initial editor
root, and the album links. Mounted imports include measured source information in the
same record, so a reopened scan can identify a photo even if the original scan stopped
as soon as the import finished. Mount changes record assigned directory IDs, source
state, and scan completion. Semantic replay restores the committed model, prototypes,
embeddings, and assigned labels without running inference again.

Maintenance queues its package work behind earlier saves. It verifies the backup
and checks the replacement against the opened package. It opens the verified result
and retires the superseded recovery entry after checking the result. Restore retains
the checked backup path when project activation fails.

```text
Import worker → create placeholders and editor roots → import finalizer commits photo,
  links, and source records → append replay record → release waiting package capture

Mount scan → stored photo IDs and source changes → replay records → same IDs on reopen
Semantic worker → commit embeddings and assigned labels → replay records → same rows on reopen

Earlier package save → maintenance backup and checked replacement → verified reopen
  → retire superseded recovery entry

Producer fails storage validation → omit rejected records → replay only committed results
```

| Verification | Test |
| --- | --- |
| A save waits after editor roots are written, then publishes the bound image, root, and album link. | `ImportInProgressDefersPackageCapture` |
| A mounted photo has its source record before the scan resumes. Its IDs and metadata survive reopening with the source offline. The rejected photo stays out. | `RecoveredMountKeepsAssignedPhotoIds` |
| Reopen restores the committed label scores and active model. A rejected embedding leaves the journal and the recovered rows untouched. | `RecoveredSemanticResultsMatchCommittedRows` |
| Maintenance creates its backup after a previously queued save finishes. | `MaintenanceWaitsForAnEarlierPackageSave` |
| Reopening verified maintenance output starts recovery from the cleaned package. | `VerifiedActivationStartsARecoveryEntryAtTheCleanedPackage` |

```powershell
$coreTargets = @('ProjectRecoveryStoreTest', 'ProjectPackageWriterTest', 'MountServiceTest', 'ImportServiceTest', 'SemanticGenerationServiceTest')
$projectTargets = @('AlbumBackendImportTest', 'MountScanCoordinatorTest', 'FolderControllerMountTest', 'ProjectMaintenanceControllerTest', 'ProjectMaintenanceApplyTest')
cmd /c scripts\msvc_env.cmd --build --preset win_release --parallel 4 --target $coreTargets $projectTargets
$coreTests = '^(ProjectRecoveryStoreTest|ProjectPackageWriterTest|MountServiceTest|ImportServiceTest|SemanticGenerationServiceTest)\.'
$projectTests = '^(AlbumBackendImportTest|MountScanCoordinatorTest|FolderControllerMountTest|ProjectMaintenanceControllerTest|ProjectMaintenanceApplyTest)\.'
ctest --test-dir build/release -N -R $coreTests
ctest --test-dir build/release -N -R $projectTests
ctest --test-dir build/release --output-on-failure --timeout 250 --parallel 1 -R $coreTests
ctest --test-dir build/release --output-on-failure --timeout 250 --parallel 1 -R $projectTests
$importTests = 'ImportFilesFailedRecordTest.*:ImportServiceTests.ImportEmptyTest:ImportServiceTests.ImportWithNonExistentFiles:ImportServiceTests.ImportIntoAMountedFolderIsRefusedBeforeAnySourceRead'
& 'build/release/alcedo_studio/tests/app/ImportServiceTest_runtime/ImportServiceTest.exe' "--gtest_filter=$importTests"
```

The Windows Release build succeeded. The recovery, writer, mount service, and semantic
suites passed 62 cases. The existing 10,000-file mount timing case was disabled. The
direct import service selection passed all four cases. The offscreen project suites
passed 105 of 116 cases. Eleven import cases skipped because optional image fixtures
were unavailable. Several folder import cases use the checked-in RAW pair. The
maintenance queue, checked replacement, and backup restoration tests
passed. The storage boundary and thread checks passed. Interactive UI verification was
skipped by request. The paced catalog benchmark belongs to BS6.

The phase changed 46 source, build, and test files with 1,623 insertions and 138 deletions.
Import, mount, and semantic recovery have separate modules. The edits to larger existing
controllers wire these owners into their current worker and project lifecycle paths.

### BS6 — Timing defaults and status

**Work and result.** Add the timed request path to the proposed writer. Use the existing
project status and Background Tasks surfaces for feedback.

1. Observe the durable edit signal and maintain the quiet and maximum deadlines.
2. Add the failure suspension and retry behavior from the design.
3. Let eligible interactive and worker edits request timed publication.
4. Keep explicit Save, lifecycle flushes, and commands with saved-package completion
   semantics on the immediate path.
5. Record the timing comparison with the existing snapshot format on disposable copies.

**Evidence.** Add `LaterEditRestartsQuietButKeepsMaximumDeadline`,
`OverdueGroupStartsAfterActivePublication`,
`FailedTimedSaveSuspendsAttemptsUntilRetry`, and
`PacedRatingsPublishFewerPackagesAndReopenWithAllRatings`.
Use controlled time and worker barriers for unit tests. Use real elapsed time only for
the optional performance run. Use the BS6 targets below.

#### BS6 completion record (2026-12-12)

Implemented from BS5 revision `6f995328e`. The implementation and tests changed 24 files
with 882 insertions and 77 deletions. The entered project's writer observes the
ordered durable journal writes. The first write opens a timed group, later writes move
its 2-second quiet deadline, and the 15-second maximum stays tied to the first write.
The writer takes the group before preparation, so edits made during preparation, capture,
or replacement have their own deadlines. Explicit saves take pending work through the
same writer and report after the package is published. Interactive ratings acknowledge
the recovery write. Interactive collection changes and automatic mount scans also use
timed publication. Automation and explicit synchronization retain their documented
package-completion boundaries.

The Background Tasks list shows queued, saving, and failed package work. Failure keeps
the work pending and shows Retry Save. Retry requests an immediate save. The recovery
store continues to hold edits until their package is published. Maintenance pauses timed
publication while it verifies and reopens its replacement. The retirement path can stop
a timed writer that is waiting on an unfinished import. A queued status update applies only
while its writer is still the entered project's writer. After a Maintenance conflict reload,
the mount scan test checks the working database and then waits for automatic publication
before checking the portable package.

The `dev` merge keeps the Lightroom catalog import's explicit save. The import runs after earlier
package saves have finished. Timed publication waits while the import is applying or awaiting
Save Project. The close prompt retains `dev`'s pending Lightroom and photo stack choices, and a
Save choice waits for the writer before closing. Import recovery still reads the existing
Boolean deletion mark and maps it to the project's photo flag.

```text
Library rating → optimistic model update → durable journal append → quiet and maximum
  deadlines → package capture and replacement → published recovery offset

Timed publication fails → keep group and publish failure status → Retry Save → settle
  editor and Library work → immediate package replacement

Maintenance → pause timed publication → take the writer in queue order → verify the
  backup and install the checked replacement → reopen the verified package
```

The Windows Release build and CTest runs used the BS6 targets below. All 133 distinct
targeted cases passed across the runs. The writer and recovery run passed all 21 cases.
The first lifecycle run passed 86 of 87 cases. The mount conflict test was updated to wait
for portable publication after local scan completion. Its rerun passed all 59 selected cases,
including the collection and automation callers and `ClosedProjectIgnoresQueuedAutosaveStatus`.
The optimistic rating check observed the model change immediately after dispatch and the
durable completion before package replacement. Storage boundary, thread API, QML syntax, and
translation XML checks passed. Interactive UI checks and the full test suite were skipped.

The temporary build and CTest records were `build.log`, `core-list.log`, `core-tests.log`,
`app-list.log`, `app-tests.log`, `focused-rebuild.log`, `focused-rerun-list.log`, and
`focused-rerun.log` under `build/tmp/background_save_scheduling/bs6/`.

`ProjectAutosaveBenchmark.PacedCatalogRatingsPersistAtBothSchedules` ran three trials for
each schedule on fresh copies of the same 9,685-photo `Photos.alcd` on C: with the existing
snapshot format. `Photos_gh_release.alcd` was unavailable, and `Photos_dev.alcd` uses project
format 0.19.0, which the branch rejects. Each trial submitted 30 ratings at intervals of
0.65 to 3.1 seconds and verified all 30 in the portable package before measuring explicit Save.
The test took 257 seconds. Its temporary output was `benchmark-photos.log` in the same directory.

| Quiet / maximum | Autosaves | Process writes | Durable acknowledgement p95 | Snapshot call p95 | Portable freshness p95 | Explicit Save |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 400 ms / 3 s | 16 | 6,909 MiB | 922 ms | 1,374 ms | 3.58 s | 1.78 s |
| 2 s / 15 s | 4 | 1,726 MiB | 40 ms | 1,242 ms | 10.72 s | 1.64 s |

The values are medians across trials. The longer schedule used one-quarter of the write I/O
and met the durable acknowledgement target. The snapshot interval includes lock acquisition
and the database copy. Exact DuckDB lock-hold duration and display latency were unmeasured.

## Verification and completion evidence

Use the existing Windows Release preset and its dependencies. Run these commands from
the repository root in PowerShell. For each phase, assign its target names to
`$phaseTargets`. Set `$phaseRegex` to their registered CTest name prefixes.

```powershell
cmd /c scripts\msvc_env.cmd --preset win_release
cmd /c scripts\msvc_env.cmd --build --preset win_release --parallel 4 --target $phaseTargets
ctest --test-dir build/release -N -R $phaseRegex
ctest --test-dir build/release --output-on-failure -R $phaseRegex
```

Use the installed vcpkg runtime path for the selected build. Keep evidence in
`build/tmp/background_save_scheduling/`. Run the selected targets only.

| Phase | Build and test targets |
| --- | --- |
| BS1 | Proposed `ProjectPackageWriterTest`. Existing `ProjectPackageBackendTest`, `StorageMaintenanceTest`, `ProjectModuleTest`, `ApplicationCloseCoordinatorTest`, and `AutomationHeadlessSessionTest`. |
| BS2 | Proposed `ProjectRecoveryStoreTest`. Existing `ProjectPackageBackendTest` and `ProjectLaunchCoordinatorTest`. |
| BS3 | `AlbumBackendRatingTest`, `AlbumBackendLibraryMarksTest`, `AlbumBackendImageDetailsTest`, `AlbumBackendImageDeleteTest`, `AlbumBackendFolderTest`, and `AutomationHeadlessSessionTest`. |
| BS4 | `EditorSaveCheckpointServiceTest`, `EditorMiniGitMaterializerTest`, `ProjectRecoveryStoreTest`, `EditorSessionCheckpointStoreTest`, `EditorSessionHistoryPortTest`, `CommitGraphTest`, `ProjectPackageWriterTest`, `PipelineMapperTest`, `MaskAssetStoreTest`, `ApplicationCloseCoordinatorTest`, and `AlbumBackendProjectTest`. |
| BS5 | `ProjectRecoveryStoreTest`, `ProjectPackageWriterTest`, `ImportServiceTest`, `MountServiceTest`, `SemanticGenerationServiceTest`, `AlbumBackendImportTest`, `MountScanCoordinatorTest`, `FolderControllerMountTest`, `ProjectMaintenanceControllerTest`, and `ProjectMaintenanceApplyTest`. |
| BS6 | `ProjectPackageWriterTest`, `ProjectRecoveryStoreTest`, `AlbumBackendRatingTest`, `AlbumBackendFolderTest`, `ProjectModuleTest`, `ApplicationCloseCoordinatorTest`, `ProjectMaintenanceControllerTest`, `MountScanCoordinatorTest`, `AutomationHeadlessSessionTest`, and the affected commands in `AutomationLibraryCommandsTest`. |

Run automation session tests headlessly with Vulkan where available. Record unavailable
tests and their cause. Use C++ owner tests for completion ordering without GUI input.

Use the same catalog input, rating sequence, storage volume, and compression for the
400 ms / 3 s and 2 s / 15 s trials. Run at least three trials per setting. Record input
to model update, durable acknowledgement, storage lock hold time, completed saves,
write I/O bytes, portable-file freshness, and explicit Save duration. Verify every rating
in the reopened package. Use an unchanged source copy for every trial.

For acceptance, require at least a threefold reduction in median write I/O on the comparable
paced workload. Rating acknowledgement p95 must improve or stay the same. Verify both timer
boundaries with controlled time. Verify that an immediate save publishes all admitted work
before it reports success. Retain the measured package freshness in the phase report.

Add one completion entry per phase with these fields.

```text
Phase, date, and status
Source revision and changed modules
Implemented behavior and actual diff size
Primary success and failure call chains
Build commands, discovered tests, results, skips, and evidence paths
Measured performance and any unavailable verification
```

## Related plans

- [Storage Query Boundary](storage_query_boundary_plan.md) owns the DuckDB lock and copy.
- [Mounted Folder](mounted_folder_plan.md) owns scan completion and lifecycle coordination.
- [Project Maintenance](project_maintenance_plan.md) owns backup and checked replacement.
- [Background Tasks and Declarative UI State](../ui/background_tasks_ui_state_plan.md)
  owns the status surface. Apply the [QML design rules](../../../../alcedo_studio/src/ui/alcedo_main/DESIGN.md)
  when adapting it.
