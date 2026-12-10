# Background saves for project packages

- Date: 2026-12-08
- Status: PS1 through PS5 complete.
- Source audit: upstream main, `9430e63ae0bd2cc62b881ba82af2e81d42321ddb`

## Decisions

| Decision | Approved behavior |
| --- | --- |
| Local durability | Recover accepted edits on the same machine by replaying a compact durable journal against the exact earlier database. |
| Autosave | Publish the portable `.alcd` after a short pause. Apply a maximum wait during continuous edits. |
| Writers in normal sessions | Keep last-writer-wins for ordinary saves. The last successful publication replaces the complete package. Keep the existing cross-process write lock and atomic replacement. |
| Recovery conflict | Keep one private copy of the exact base. If the package and local work diverged, ask which to open. Keep both available. |
| Close after save failure | Offer Retry and Keep Project Open. Keep the edits and the previous package available. |

The pause and maximum wait start at **400 ms and 3 s**. These are implementation defaults for the
first performance run. The maximum applies to starting a save when the writer is free. If a save
is already running at that point, start the next save when that save ends.

## Product behavior

- Show a new rating immediately as pending. Confirm the edit after the owner commits it to the
  live database and records it durably in the journal. Show that the project is saved after the
  package includes it.
- Accept more rating clicks while a save runs. Preserve the order of edits to the same photo.
  If an edit fails, report the error and show the last committed value when no later edit is pending.
- Use the existing task and project status surfaces. Show one pending project save for a burst of
  edits. Show a persistent failure with Retry. Keep the current keyboard access and focus behavior.
  On failure, suspend timed publication until the user retries or requests Save Project.
- Make **Save Project** request publication immediately. Complete it after the package includes
  changes accepted before that request and the relevant editor checkpoint has finished.
- Wait for publication before a normal close, project switch, or exit completes. Keep the event
  loop responsive during the wait. On failure, retain the current project and its work.
- Keep the Editor → Library route and Editor **Ctrl+S** as editor checkpoints. Include committed
  editor history in the next project package. Keep editor history and its journal recoverable.
- Keep the byte layout and supported versions of `.alcd`. Preserve the existing automation method
  names and response fields. A command that currently completes after a package save still waits
  for publication. Post its reply when the save completes and keep the UI thread free.
- Keep the package portable at its last successful save. A copy made while a save is pending
  contains the last published state. The local recovery files stay on the originating machine.
- Keep the existing project-maintenance backup, checked replacement, and restore rules. Keep
  normal export and thumbnail-cache writes under their current owners.

Follow [the QML design rules](../../../../alcedo_studio/src/ui/alcedo_main/DESIGN.md). Use the
existing task status and dialog components for pending, failed, and recovery states. Use localized
action labels and accessible names. Keep the same information in the task view at narrow widths.

## Source audit and dependencies

The November 28 investigation used a disposable copy of a 211 MB project. The Release headless
command took a median of 1.94 s for six single-photo ratings. Each rating replaced the package.
An isolated measurement put a representative one-row transaction at about 8 ms and the full
copy and package write at about 975 ms. These measurements predate the audited revision.

| Owner and source | Behavior at the audited revision |
| --- | --- |
| [Library rating dispatch](../../../../alcedo_studio/src/ui/alcedo_main/album_backend/library_mutation_operations.cpp) and [ImageController](../../../../alcedo_studio/src/ui/alcedo_main/album_backend/image_controller.cpp) | One target uses `SetImageRating` and rewrites the package on the UI thread. Multi-photo rating, deletion, and mark actions have worker entry points. |
| [FolderController](../../../../alcedo_studio/src/ui/alcedo_main/album_backend/folder_controller.cpp) and [mount commands](../../../../alcedo_studio/src/ui/alcedo_main/album_backend/folder_controller_mount.cpp) | Folder mutations and mount command completion callbacks call `SaveProjectState` synchronously. Photo links, descriptions, and rating reasons have separate synchronous callers in `ImageController`. |
| [Adjustment paste](../../../../alcedo_studio/src/ui/alcedo_main/album_backend/adjustment_transfer_apply_coordinator.cpp) and [semantic generation](../../../../alcedo_studio/src/ui/alcedo_main/album_backend/semantic_generation_controller.cpp) | HDR metadata changes from paste and semantic-generation completion can package on the UI thread. |
| [ProjectHandler](../../../../alcedo_studio/src/ui/alcedo_main/album_backend/project_handler.cpp), [ProjectModule](../../../../alcedo_studio/src/ui/alcedo_main/album_backend/project_module.cpp), and [close coordinator](../../../../alcedo_studio/src/ui/alcedo_main/album_backend/application_close_coordinator.cpp) | The project has a package mutex, direct save calls, and worker save jobs. The loader also saves the departing project. Close waits for editor and mount work before persisting. Preview-only projects skip package saves on leave. |
| [Import completion](../../../../alcedo_studio/src/ui/alcedo_main/album_backend/import_export.cpp), [mount scans](../../../../alcedo_studio/src/ui/alcedo_main/album_backend/mount_scan_coordinator.cpp), and [maintenance controller](../../../../alcedo_studio/src/ui/alcedo_main/album_backend/project_maintenance_controller.cpp) | These paths can publish on workers. Maintenance also owns guarded package apply and restore. |
| [StorageMaintenance](../../../../alcedo_studio/src/storage/store/storage_maintenance.cpp) and [package backend](../../../../alcedo_studio/src/app/project_package_backend.cpp) | The storage owner holds its lock across the full database copy. The package backend streams the payload and replaces the file while holding a cross-process write lock. Maintenance additionally checks package identity. The temp sweep removes abandoned runtime workspaces. |
| [WorkspaceRouter](../../../../alcedo_studio/src/ui/alcedo_main/album_backend/workspace_router.cpp) and [editor checkpoint store](../../../../alcedo_studio/src/ui/alcedo_main/album_backend/editor_session_checkpoint_store.cpp) | Editor → Library requests a background history checkpoint to the live database. This path does not call the package writer. |

### Related plans

- [Storage query boundary](storage_query_boundary_plan.md) defines the storage lock, checked
  database copy, and snapshot failure behavior.
- [Mounted folders](mounted_folder_plan.md) defines when scans may write and how lifecycle
  operations wait for them.
- [Project maintenance](project_maintenance_plan.md) owns backup, current-package checks, and
  recovery from a failed activation. This design uses the same exclusion for publication.

## Owners and execution order

| Owner | Responsibility |
| --- | --- |
| Image, library, editor, and import owners | Validate and commit changes through their current storage APIs. Report the actual commit result. |
| `ProjectHandler` and proposed `ProjectPackageWriter` | Create one writer for each entered runtime. Schedule timed saves and immediate saves. Settle accepted work before a project leaves. Deliver results to the originating callers. |
| `ProjectPackageService` | Own package paths and the last written checksum. Stage and publish one consistent package. Preserve existing checksum and lock rules. |
| Proposed `ProjectRecoveryStore` | Keep the exact base and the durable replay journal. Manage local session records, publication offsets, and recovery choices. |
| `ProjectModule` and lifecycle coordinators | Own the user-visible pending and failed states. Wait for explicit save and close through completion callbacks. Retain the project on failure. |

The writer has one active publication and one pending group. A request joins the pending group
after its owner commits and records the change durably. It carries a save reason, a completion callback when required,
and the times needed for scheduling. It carries no photo rows or mutable project data.

Use a condition variable and a joined worker. Take the pending group under the writer mutex before
capture begins. A request that arrives during capture or publication joins the next group. Complete
only the requests taken by the successful save. Use this ordering even when the first package
happens to include a change from the next group.
Once publication starts, let it finish. The writer delivers the close result after the attempt.

Use the existing database snapshot for an independent point-in-time package. The writer owns the
snapshot file until publication ends. Use the existing storage lock during capture. Write package
metadata for that snapshot. Derive its table summary from the staged database. Preserve the
project UUID, format information, and ID allocator requirements. Release the live database lock
before streaming and replacing the package. Remove staging files after their last use.
Keep the pinned base metadata available for replay. On recovery, derive diagnostic counts from
the replayed database.

The storage copy can still hold the shared lock for hundreds of milliseconds. Keep rating
admission, visual feedback, and refresh scheduling free of synchronous storage calls. Post the
rating write to a serial worker. Update rating-dependent sort, filter, and selection statistics
after the commit. Use the current storage copy algorithm. Measure its lock time and worker queue
delay as part of verification.

### File and API map

These are proposed interfaces. Use current owner types for arguments and results wherever they
already express the operation.

| Location | Operation and result |
| --- | --- |
| New `app/project_package_writer.{hpp,cpp}` | `RequestSave` accepts a timed or immediate request and a completion callback. Each callback receives the publication result and the failed step, if any. The worker processes one request group at a time. |
| `app/project_package_service.cpp` and `app/project_package_backend.cpp` | Prepare the existing package bytes and checksum. Publish the staged file under the write lock. Report a busy lock or file error and retain the previous package. Keep maintenance's current-package check. |
| New `app/project_recovery_store.{hpp,cpp}` | Pin the immutable base and register the session. Append typed records. Bind prepared and published checksums to journal offsets. Return a replay source, a conflict, or an error. |
| `app/image_pool_service.cpp` and the image store | Accept an image ID and rating. Commit the metadata rating and the derived search column in one transaction. Publish the pool change after success. A failed write must not leave a dirty rating for a later sync to publish. |
| `ui/alcedo_main/album_backend/project_handler.cpp` and lifecycle controllers | Own the writer and workspace lifetime. Request a save after the relevant owners finish. Run project UI completions on the Qt thread after publication. |
| `ImageActionsController.qml`, `ProjectLaunchController.qml`, and existing task surfaces | Show pending ratings and the save result. Present Retry and the recovery choices. Keep the same service entry points for keyboard and pointer actions. |

Register new app sources in `alcedo_studio/src/app/CMakeLists.txt`. Add focused tests to the app or
UI target that owns the workflow. Update the defining headers and their direct callers together.

### Call chains

~~~text
Rating click → LibraryMutationOperations → update pending rating in model → serial rating write
  → ImagePoolService and ImageStore commit → durable replay record → publish committed rating
  → schedule package → timed writer → snapshot → package replace → publish saved state

Save Project → settle earlier mutations and editor checkpoint → immediate publication request
  → writer completes publication → project status and automation reply

Close, switch, or exit → stop or settle existing producers → final collection and sync by owners
  → immediate publication request → success → retire runtime and release workspace
  → failure → keep runtime and local data → Retry or Keep Project Open

Storage or package failure → report the failed owner operation → retain published package
  → retain base and completed journal records → retry publication from the working database
~~~

Use the existing ordered task completions and lock owners. An executable ordering test pauses the
writer after it captures rating A. A second owner then commits rating B while A is publishing.
The completion of A must leave B pending. A second test delays editor materialization across a
Save Project request. Publication starts only after materialization reports success. A failed save
must not complete a waiting close, even if an earlier publication has succeeded.

## Local crash recovery

### Base package and replay records

Recover by opening a verified older database and replaying the durable journal. Use a per-user
local application data directory for the base and the journal. Keep the live DuckDB and its WAL
in the runtime workspace. The abandoned-workspace sweep can remove the runtime after a crash.

- Pin an immutable copy of the exact verified `.alcd` when a project enters. Do this on the loader
  worker before enabling edits. A second session could replace the package before the first edit.
  Pin and unpack from the same verified input. Opening the path twice can read different versions.
- Keep one private base per session. Share an identical verified base across local sessions.
  Identify it by its package checksum and project UUID. Use the current package verification and
  unpack paths. For a new project, record its project UUID and empty database initialization.
- Retain the pinned base and full compact journal until retirement. Each autosave advances the
  replay start for its exact published package. It does not create another private copy. The disk
  cost is one retained base plus committed change records and any required new asset bytes.
- Create a versioned journal with length-framed, checksummed records. Store the operation type,
  stable IDs, and committed values. Give each owner a typed replay operation. Use existing
  deterministic representations, including editor history operations. Store asset bytes only
  when replay cannot obtain them from the base or from an earlier record in the same journal.

| Owner | Data the replay needs |
| --- | --- |
| Library and image | Resolved image and element IDs, normalized field changes, allocated folder IDs, links, and catalogue removals. |
| Editor and masks | History operations, version heads, and required immutable asset data. |
| Import and mounts | Accepted IDs, metadata, source records, and collection and photo relations for each completed batch. |
| Semantic and captions | Persisted model IDs, embeddings, descriptions, and labels. |
| Project cleanup | The exact result of any normal cleanup that changes recoverable state. |

Replay through the storage owners in a fresh workspace. Use the stored values and assigned IDs.
Replay must work with source photos offline and with the semantic model stopped. Effects outside
the project, such as a source file operation, run only on the original request. Keep thumbnail
data and user preferences with their current owners.

### Commit and publication boundaries

Hold the project commit ordering lock from the live mutation through the durable append. Use one
record for a logical commit. For a batched operation, record each completed sub-operation that the
owner can retain independently. Acknowledge only the edits whose database commit and journal
append succeeded. Capture the database and its exact durable journal offset under the same
exclusion. Release the lock before streaming the package.

When a database commit fails, report its error. A failed commit has no complete replay record.
If the database commit succeeds but the append fails, block later mutations and publication.
Retain the minimal replay record in memory. Show the error and let Retry append the same record.
Verify the append boundary before retrying if the first flush result was ambiguous. A process
exit in this interval can lose the unconfirmed edit. Every earlier durable edit remains recoverable.

Keep the editor journal in the local recovery directory. Retain its records until the editor
checkpoint commits and the project replay record becomes durable. Replay the project journal
first. Then use the editor owner's existing alignment against stored history to remove any
already materialized prefix. Report recovery failures from the owning operation.

Record the canonical package path, project UUID, base checksum, and the last published checksum
and journal offset in an atomically written local record. Record the staged checksum and offset
before replacement. Keep the current workspace owner lock for active sessions.

A process can die after replacement and before the local record advances. On reopen, verify the
portable package. A match to the previous or staged package checksum selects the exact replay
offset. Replay the suffix only. Use the pinned base and full journal for recovery when the
on-disk file diverged. An incomplete final record from an interrupted append is excluded.
An invalid complete record stops replay and preserves the recovery files. A valid durable
record can restore an edit whose success had yet to reach the UI at the time of the crash.

### Conflict and retirement

If the on-disk package differs from both known versions, offer **Open Saved Project** and
**Recover as Copy**. Opening saved work leaves the recovery entry available. To recover as a copy,
restore the pinned base, replay its records, and settle the editor journal. Ask for a new unused
`.alcd` path. Verify that the destination is unused under its write lock. Publish and open
the copy. Keep the original package and retain the recovery entry until the copy opens.
If multiple sessions have recovery entries, ask which entry to use.

The crash guarantee covers Alcedo process termination on readable local storage. Keep a recovery
entry until clean retirement, successful recovery, or explicit discard. A verified published
package that covers the full journal and has no pending editor records permits cleanup.

## Implementation phases

| Phase | Deliverable | Dependencies | Expected changed lines | Status |
| --- | --- | --- | ---: | --- |
| PS1 | One package writer and immediate lifecycle saves | Existing package and storage owners | 750–1,200 | Complete |
| PS2 | Local base, journal, and recovery publication | PS1 and editor recovery | 1,200–1,850 | Complete |
| PS3 | Replay for Library mutations | PS2 | 1,050–1,650 | Complete |
| PS4a | Replay for editor history and assets | PS2–PS3 | 700–1,200 | Complete |
| PS4b | Replay for import, mounts, and semantic data | PS2–PS3 | 1,000–1,650 | Complete |
| PS5 | Activate bounded autosave and migrate package callers | PS1–PS4b | 1,000–1,700 | Complete |

Split editor checkpoint replay from import and semantic replay because they have different owners
and failure cases. Enable the durability promise and timed publication after all replay checks pass.

### PS1 — Package writer and lifecycle waits

1. Add the writer beside the package service. Keep worker start, scheduling, and join under the
   runtime owner. Use immediate requests for current package saves.
2. Move active-project capture and publication behind the writer. Remove the independent
   departing-project save. Keep maintenance publication and restore exclusion.
3. Make `ProjectModule` and `ApplicationCloseCoordinator` wait by continuation. Settle the editor
   and mount work before final capture. Preserve preview-only and discard behavior.
4. Preserve automation results through the existing deferred reply mechanism.

Success — editor and prior writes finish → publish → Save Project reports success.

Failure — capture or replace fails → report failed step → retain the runtime. Verify with
`SaveWaitsForThePendingEditorCheckpoint`, `CloseSaveFailureKeepsProjectOpen`, and
`PreviewCloseLeavesPackageBytesUnchanged`. Use `ProjectPackageBackendTest`,
`AlbumBackendProjectTest`, and `ApplicationCloseCoordinatorTest`. Finish when the modified
immediate callers preserve their success and failure behavior.

#### PS1 completion record (2026-12-09)

**Status:** Complete. Each loaded project has a joined package writer. Explicit save, close,
switch, and exit wait for publication through their existing entry points.

**Primary success paths**

~~~text
File > Save Project or project.save
  -> ProjectModule waits for editor and accepted library work
  -> ProjectHandler requests publication
  -> ProjectPackageWriter captures DuckDB and reads metadata from the staged database
  -> ProjectPackageService replaces the package
  -> ProjectModule reports the result or completes the automation reply

Project close, application exit, or session.shutdown
  -> ApplicationCloseCoordinator waits for the editor, project work, and the stopped mount worker
  -> ProjectModule requests the same writer
  -> ProjectModule retires the runtime after publication

Project switch
  -> ProjectHandler's loader waits for the editor, library work, and stopped mount worker
  -> the departing project's writer publishes before the loader activates the replacement
~~~

A write or capture failure reaches the original caller with the failing step. The open project and
previous package remain available. The quit dialog offers **Retry** and **Keep Project Open**. A
preview close only flushes the thumbnail index. Maintenance apply and restore share the writer's
exclusion, including when restore runs after runtime retirement. Existing immediate library callers
can await the writer's result.

| Verification | Test |
| --- | --- |
| Two immediate requests get separate results. A lock failure preserves the existing package and a subsequent save reopens. | `WriterReportsEachPublicationAndCanRetryAfterLockFailure` |
| The first package write follows the editor checkpoint and accepted library work. | `SaveWaitsForThePendingEditorCheckpoint`, `SaveWaitsForAnAcceptedLibraryWrite` |
| Final capture waits for the mount worker. Discard waits for the retained editor image to close. | `ProjectCloseWaitsForTheStoppedScanWorker`, `DiscardClosesTheRetainedImageBeforeQuitting` |
| A failed close or switch keeps the current project and a retry can finish. | `CloseSaveFailureKeepsProjectOpen`, `FailedDepartingSaveKeepsTheEnteredProject` |
| Preview close preserves the package bytes and modification time. | `PreviewCloseLeavesPackageBytesUnchanged` |
| Automation receives publication failure and the app stays available to retry shutdown. | `SaveAndShutdownReportPublicationFailureAndKeepProject` |
| Maintenance keeps the newer package after a conflict and can restore a verified backup. | `ConflictingMarkSaveRequiresConfirmationToReloadNewerSave`, `ActivationFailureRestoresVerifiedBackupAndReopens` |

Windows Release verification finished with 89 passing cases and three optional external
package cases skipped. The run used the worktree's Release build and the shared dependencies on C:.
The build used a local copy of the pinned QuickQanava sources to keep Qt's generated paths on D:.
The three edited QML files parsed successfully.

~~~powershell
cmd /c scripts\msvc_env.cmd --build --preset win_release_shared --target ProjectPackageBackendTest AlbumBackendProjectTest ApplicationCloseCoordinatorTest ProjectModuleTest AutomationProjectCommandsTest ProjectMaintenanceControllerTest AlbumBackendFolderTest AlbumBackendImageDeleteTest AlbumBackendImportTest --parallel 8
ctest --test-dir build/release -R '^(ProjectPackageBackendTest|AlbumBackendProjectTest|ApplicationCloseCoordinatorTest|ProjectModuleTest|AutomationProjectCommandsTest|ProjectMaintenanceControllerTest)\.|(RenameAndMove_PersistAfterProjectReopen|AddToAlbumSurvivesReload|ImportIntoSubfolder_PersistsAcrossFreshProjectLoad)$' --output-on-failure
~~~

The writer implementation is 135 lines. The existing host wires the editor, background tasks,
and mount coordinator. The package service retains publication and checksum handling.

PS2 owns local crash recovery. PS5 owns timed publication and the single-photo rating latency target.

### PS2 — Base storage, journal, and recovery

1. Add `ProjectRecoveryStore`, framed records, and a process test fixture. Pin and verify a real
   package. Verify the empty-base representation with a new-project fixture.
2. Add the commit ordering boundary. Block later writes and snapshots on a failed append.
   Implement retry of the same record. Test with a real database commit and injected I/O failure.
3. Split package staging from replacement. Record both checksum and offset pairs. Terminate
   helper processes at append and replace boundaries.
4. Add the recovery choice to project open. Use `ProjectService` for the replay workspace.
   Publish a recovered copy through `ProjectPackageService`.

Success — terminate after durable append → open exact base → replay expected values.

Failure — corrupt record or failed publication → preserve base and completed records → show error.
Verify `InterruptedAppendLeavesEarlierEditsRecoverable`,
`FailedJournalAppendBlocksPublication`,
`ReplaceBeforePublicationRecordUpdateReplaysOnlyTheSuffix`, and
`RecoverAsCopyLeavesOriginalPackageIntact`. Use `ProjectPackageBackendTest` and
`AlbumBackendProjectTest`. Finish when each interrupted publication point restores the expected
state and both conflict choices retain the other version.

#### PS2 completion record (2026-12-09)

**Status:** Complete on `design/project-package-saves` at PS1 revision `a29b87416` plus the
PS2 working-tree changes. The portable package format is unchanged. The per-user recovery
directory contains versioned session records, shared checksum-addressed base packages, and
framed rating records. A new project starts from its recorded UUID and an empty database.

- Project load → `ProjectHandler` → `OpenProjectWithRecovery` → verify and unpack the
  same staged package bytes → attach the recovery store before enabling edits.
- Typed rating commit → `ProjectRecoveryStore::CommitRating` → image-store database
  commit → flush and sync the framed record. A failed append retains the exact pending record
  and blocks the next typed mutation and package capture. Retry resumes at the last durable
  offset.
- Save → `ProjectPackageWriter` → capture the database and durable offset together →
  `ProjectPackageService` → record the staged checksum and offset while holding the
  replacement lock → replace the package → record the published checksum and offset.
- Reopen after termination → verify the package checksum → select the matching offset →
  replay its suffix through `ProjectService`. Corrupt complete records report an error and
  keep the recovery files.
- Divergent package → `ProjectModule` → Open Saved Project keeps the local recovery
  entry available, or Recover as Copy replays from the pinned base and publishes to an unused
  path. The original package stays available. The recovered entry is retired after activation.

The process fixture terminates a child after a partial append, after staging and before
replacement, and after replacement and before the publication record advances. The Library
project test exercises both conflict choices through `ProjectModule`. Normal Library mutations
start using the journal in PS3, and editor history replay is PS4a.

The loader uses a private temporary copy under the recovery directory. Termination during this
initial copy can leave unregistered staging files. Normal loader completion removes them.

Verification used the Windows Release build in the D: worktree with shared dependencies.

~~~powershell
cmd /c scripts\msvc_env.cmd --build --preset win_release_shared --target ProjectPackageBackendTest AlbumBackendProjectTest ProjectMaintenanceControllerTest --parallel 4
ctest --test-dir build/release -R '(InterruptedAppendLeavesEarlierEditsRecoverable|FailedJournalAppendBlocksPublication|ReplaceBeforePublicationRecordUpdateReplaysOnlyTheSuffix|PreparedPackageBeforeReplaceKeepsPublishedOffset|CorruptCompleteJournalRecordKeepsEarlierRecoveryFiles|RecoverAsCopyLeavesOriginalPackageIntact)$' --output-on-failure
ctest --test-dir build/release -R '^(ProjectPackageBackendTest|AlbumBackendProjectTest|ProjectMaintenanceControllerTest)\.' --output-on-failure
~~~

The Release build and final targeted runs exited with code 0. All six recovery tests passed.
Across the three suites, 71 tests passed and three optional tests skipped because
`ALCEDO_TEST_PACKED_PROJECT_PATH` was unset. The crash fixtures use short Windows paths and
persist Library file bindings, so normal project-open cleanup retains their photos. The package
suite also verified byte compatibility and a database larger than 2 GiB. The QML parsed with
`qmlformat`; the translation file parsed as XML. The desktop dialog was not exercised manually.
Package latency was not measured in PS2.

### PS3 — Library mutation replay

1. Record deterministic ratings, marks, captions, rating reasons, folder changes, photo links,
   and catalogue removals through the current owners.
2. Run single and multi-photo ratings on a serial worker. Validate stable identities before
   writing. Apply pending values through the thumbnail and selection owners.
3. Record allocated IDs and committed metadata. Replay removals without repeating any source
   file action. Compare live and recovered values through normal owner reads.

Success — accepted Library changes → terminate → replay → verify ratings, marks, and links.

Failure — owner write fails → no acceptance → display the committed value when newer pending
writes have settled. Verify `CommittedRatingSurvivesProcessTermination`,
`ReplayedFolderLinkHasTheSameElementId`, `ReplayOfRemovalDoesNotTouchSourceFiles`,
and `FailedOlderRatingKeepsLaterPendingValue`. Use `AlbumBackendRatingTest`,
`LibraryMutationOperationsTest`, `AlbumBackendFolderTest`, `AlbumBackendImageDeleteTest`,
and `AutomationLibraryCommandsTest`. Finish when each Library record restores the same state.

#### PS3 completion record (2026-12-09)

**Status:** Complete on `design/project-package-saves` after `6627565c3`. The journal
retains its original rating frames and adds versioned Library records. Each record carries
a field edit or the identifiers of committed catalogue changes.

- Click or keyboard rating → `LibraryMutationOperations` → pending thumbnail and selection
  values → joined serial rating worker → check the element and image binding → commit the
  image row and its search columns → flush the recovery record → complete the request.
  A failed earlier request leaves the newer pending value visible.
- Marks and text → Library mutation owner → validated image or file field edit → durable
  frame. Folder operations, links, and removals record committed identifiers from the Sleeve
  operation. Library removal also deletes the history graph and unbound image in the catalogue
  transaction.
- Recovery open → verify the matching package → replay the suffix → apply the original owner
  operations. A new folder uses its recorded element identifier. Removing a Library record
  only affects the catalogue and leaves the source file available.

The legacy synchronous C++ rating entry returns the serial worker's result for automation
callers that expect immediate completion. The Library action starts asynchronously. The PS3
callers still request package publication. Bounded autosave is in PS5. Editor, import, mount,
and semantic recovery records are implemented in PS4a and PS4b.

Windows Release verification used the worktree's shared dependency preset.

~~~powershell
cmd /c scripts\msvc_env.cmd --build --preset win_release_shared --target ProjectPackageBackendTest AlbumBackendRatingTest LibraryMutationOperationsTest AlbumBackendFolderTest AlbumBackendImageDeleteTest AutomationLibraryCommandsTest --parallel 4
ctest --test-dir build/release -R '(CommittedRatingSurvivesProcessTermination|ReplayedFolderLinkHasTheSameElementId|ReplayOfRemovalDoesNotTouchSourceFiles|FailedOlderRatingKeepsLaterPendingValue)$' --output-on-failure
ctest --test-dir build/release -R '^(ProjectPackageBackendTest|AlbumBackendRatingTest|LibraryMutationOperationsTest|AlbumBackendFolderTest|AlbumBackendImageDeleteTest|AutomationLibraryCommandsTest)\.' --output-on-failure
~~~

The build and both runs exited with code 0. All four focused tests passed. The six affected
suites reported 87 passes and three skips. The skipped deletion tests require the optional
`raw/airplane` data. The changed QML passed parsing, and the automated controller tests
ran offscreen. Desktop interaction tests were omitted at the user's request.

### PS4a — Editor history and asset replay

1. Record editor history and required asset bytes through their owners. Keep editor journal
   records until the project record is durable. Exercise replay with a materialized prefix.
2. Replay a project with branches, versions, and an embedded mask. Validate restored asset
   references and version heads through the editor owner.

Success — replay the project records → align the editor journal → restore history and assets.

Failure — the checkpoint or append fails → preserve editor records → report the failed step.
Verify `ReplayedCheckpointKeepsVersionHeadsAndMaskAssets` and
`CheckpointReplayConsumesTheMatchingEditorJournalPrefix`. Use `EditorMiniGitMaterializerTest`
and `AlbumBackendProjectTest`. Finish when both a truncated and retained editor journal
recover the same history after package publication.

#### PS4a completion record (2026-12-09)

**Status:** Complete on `design/project-package-saves` after `402054903`.

- Editor checkpoint → `EditorMiniGitMaterializer` → persist the existing immutable
  materialization and append its recovery record under the project capture lock. The editor
  owner can then consume the captured sequence range. A failed append leaves the editor
  journal available and blocks package capture until the same append succeeds.
- Version changes and history writes outside the editor → `PipelineMgmtService` → persist
  Version refs, checkpoint labels, and new commit objects in one recovery record. Mask
  insertion journals compressed pixels only when the asset key is absent from the project.
- Project open → select the verified package offset → apply package records → align the
  session's editor records against stored history → apply a missing suffix through the
  existing history applier. The loader makes that suffix durable before consuming it.
  Recover as Copy reads the original editor records until the new package activates.

The project record uses the existing commit, Version ref, and edit-state serializers. It
keeps editor journals alongside their session record. Normal saves let the live
journal owner drop the captured sequence range, so later records stay available.

Windows Release verification used the worktree's shared dependency preset.

~~~powershell
cmd /c scripts\msvc_env.cmd --build --preset win_release_shared --target EditorMiniGitMaterializerTest AlbumBackendProjectTest ProjectPackageBackendTest --parallel 4
ctest --test-dir build/release -R '(ReplayedCheckpointKeepsVersionHeadsAndMaskAssets|CheckpointReplayConsumesTheMatchingEditorJournalPrefix|FailedProjectAppendPreservesEditorJournal)$' --output-on-failure
ctest --test-dir build/release -R '^(EditorMiniGitMaterializerTest|AlbumBackendProjectTest|ProjectPackageBackendTest)\.' --output-on-failure
~~~

The build and both runs exited with code 0. All three focused tests passed. The project-open
test checked a retained and an already-consumed editor prefix against the same two-commit
history. The three affected suites reported 78 passes, three optional external package
fixture skips, and zero failures. The automated controller tests ran offscreen.

### PS4b — Import, mount, and semantic replay

1. Record committed import and mount batches. Preserve allocated IDs and captured metadata.
   Replay with the source directories offline.
2. Record stored semantic results. Replay with the model stopped. Verify search after reopen.
3. Inventory remaining persisted writes. Require an owner replay operation for every normal
   mutation. Start a fresh recovery entry after checked maintenance activation.

Success — replay completed import and model batches → stored rows and relations match.

Failure — an incomplete batch does not report success → preserve earlier completed batches.
Verify `ReplayRestoresImportedPhotosWithSourceOffline` and
`ReplayRestoresSemanticResultsWithoutModel`. Use `AlbumBackendImportTest`,
`MountScanCoordinatorTest`, `ProjectMaintenanceApplyTest`, and
`LibrarySearchColumnsTest`. Finish when the live and replayed data agree for all inventoried owners.

#### PS4b completion record (2026-12-09)

**Status:** Complete on `design/project-package-saves` after `a36bd336b`.

- Import finalization → commit photos and their Library entries → record stored metadata,
  paths, source measurements, album links, root pipelines, and initial Versions. Recovery
  restores the original IDs and links without reading any source file.
- Mount scans and manual mount actions → commit each owner's changes and record folder IDs,
  source state, paths, and scan time under the package capture lock. An incomplete batch
  reports failure and earlier complete records remain available for replay.
- Semantic generation → persist model, prototypes, embeddings, and assigned labels → record
  the stored rows. Recovery restores search without loading the model. Model activation,
  clearing, and removal use the same journal. HDR changes use the existing image owner.
- Checked maintenance → open the verified replacement with a fresh recovery entry → verify
  activation → retire the previous entry. Restoration opens the verified backup the same way.

Windows Release verification used the shared dependency preset. The automated import and mount
controllers ran offscreen. Desktop interaction tests were omitted at the user's request.

~~~powershell
cmd /c scripts\msvc_env.cmd --build --preset win_release_shared --target ProjectPackageBackendTest AlbumBackendImportTest MountScanCoordinatorTest ProjectMaintenanceApplyTest LibrarySearchColumnsTest --parallel 4
ctest --test-dir build/release -R '(ReplayRestoresImportedPhotosWithSourceOffline|ReplayRestoresSemanticResultsWithoutModel|VerifiedActivationStartsARecoveryEntryAtTheCleanedPackage)$' --output-on-failure
ctest --test-dir build/release -j 2 -R '^(ProjectPackageBackendTest|AlbumBackendImportTest|MountScanCoordinatorTest|ProjectMaintenanceApplyTest|LibrarySearchColumnsTest)\.' --output-on-failure
ctest --test-dir build/release -R '^AlbumBackendImportTest\.' --output-on-failure
~~~

All three focused tests passed. The first five-suite run passed 104 tests and skipped 11.
Five import cases failed because `raw/airplane` was absent. Those five now use the checked-in
CI RAW pair. The import suite rerun passed 27 tests and skipped 11 optional cases. Together
the final results for the five affected suites are 109 passes, 11 skips, and zero failures.

### PS5 — Bounded autosave and caller migration

1. Start the quiet deadline on the first durable change. Update it for later changes. Keep the
   first maximum deadline. Start an immediate request at the earliest available turn.
2. Route photo mutations, folders, HDR paste, semantic generation, deletes, imports, and scans.
   Keep completion ordering. Report package failures. Preserve the current automation response shape.
3. Drain and suspend the writer during maintenance apply or restore. Keep the current-package
   check for maintenance marks. Resume only after activation or restore completes.
4. Check remaining direct writers. Use the ordinary editor route to verify that view changes
   do not force a package write. Measure responsiveness and the number of replacements.

Success — an input burst → durable records → one package → reopen reads final values.

Failure — package replace fails → preserve the previous file and replay records → offer Retry.
Verify `BurstRatingsPublishOnceAfterThePause`, `ContinuousRatingsStartSaveByTheMaximumWait`,
`CompletionOfFirstSaveLeavesLaterRatingPending`, and `MaintenanceWaitsForRunningPublication`.
Use `AlbumBackendRatingTest`, `AutomationLibraryCommandsTest`, `MountScanCoordinatorTest`,
`ApplicationCloseCoordinatorTest`, and `ProjectMaintenanceApplyTest`. Finish when timing, reopen,
and conflict recovery checks pass.

#### PS5 completion record (2026-12-09)

**Status** Complete on `design/project-package-saves` after `5348d422c`.

- Rating input → update the Library model → commit the live row on the serial rating worker →
  append the recovery record → schedule package publication. Album changes, Library marks,
  captions, deletes, editor checkpoints, HDR paste, imports, mounts, and semantic results
  use the same durable-change notification. An unchanged HDR flag leaves the journal alone.
- Portable publication → wait for 400 ms of quiet or the original 3 s deadline → take the group
  → capture the database and journal offset → replace the package. A change committed during
  publication joins the next pending group. Imports can hold capture until committed file rows
  accompany their history roots. The staged copy lives inside the locked runtime workspace.
- Save Project and leaving a project → settle admitted writes and the editor checkpoint →
  request immediate publication. Editor-to-Library navigation uses the editor checkpoint and
  ordinary autosave schedule. A package failure keeps the local records and exposes Retry Save.
- Maintenance → pause and drain the writer before checked marks, apply, or restore → verify
  activation → resume. Cleanup for a discarded workspace can run while publication is paused.

Windows Release verification used the shared dependency preset. The selected suites ran
offscreen. The startup sweep and maintenance reopen checks were rerun after fixing the failures
from the first broader run. `qmlformat` parsed the autosave error and Retry Save UI.

~~~powershell
cmd /c scripts\msvc_env.cmd --build --preset win_release_shared --target ProjectPackageBackendTest AlbumBackendRatingTest AutomationLibraryCommandsTest MountScanCoordinatorTest ApplicationCloseCoordinatorTest ProjectMaintenanceApplyTest ProjectMaintenanceControllerTest AlbumBackendProjectTest AlbumBackendImportTest AlbumBackendFolderTest AlbumBackendImageDeleteTest FolderControllerMountTest --parallel 4
ctest --test-dir build/release -R '^(ProjectPackageBackendTest|AlbumBackendRatingTest|AutomationLibraryCommandsTest|MountScanCoordinatorTest|ApplicationCloseCoordinatorTest|ProjectMaintenanceApplyTest|ProjectMaintenanceControllerTest|AlbumBackendProjectTest|AlbumBackendImportTest|AlbumBackendFolderTest|AlbumBackendImageDeleteTest|FolderControllerMountTest)\.' --output-on-failure
~~~

The final Release run reported 248 passes, 18 skips, and zero failures across 266 selected
cases. The skips cover 17 optional fixture cases and the opt-in benchmark. All three benchmark
modes passed in separate invocations.

The optional offscreen benchmark used disposable copies of `Photos.alcd` on D:. The original
`Photos_gh_release.alcd` filename was absent. The source package was 218,380,792 bytes. Each
run queued 30 ratings on one Library event-loop turn.

| Mode | Photos at start | Input to model p95 | Input to commit acknowledgement p95 | Elapsed to the observed replacement | Replacements |
| --- | ---: | ---: | ---: | ---: | ---: |
| Burst | 9,557 | 0.047 ms | 4.20 s | 5.48 s | 1 |
| Rating sort | 9,685 | 0.088 ms | 2.32 s | 3.79 s | 1 |
| Explicit save underway | 9,557 | 0.085 ms | 5.98 s | 10.73 s | 2 |

The active-save run includes the explicit save and the later autosave. The sorted run added
780 bytes to the recovery journal. The two runs that overlapped startup work added 2,191,018
bytes each across the measurement window. The November baseline measured a synchronous
headless command end to end. The current measurements time the Library controller on a
disposable package. A fresh same-disk control, storage-lock duration, and physical display
paint latency remain unmeasured.

To repeat the benchmark, set `ALCEDO_RATING_PERFORMANCE_PACKAGE` to a compatible package and
`ALCEDO_RATING_PERFORMANCE_MODE` to `burst`, `sorted`, or `publishing`. Select
`LargeProjectRatingBurstBecomesVisibleBeforePublication` with `ctest -V -R`.

## Verification

- Run a Windows Release scenario on a disposable package near 211 MB. Compare a clean baseline
  and the change on the same disk, Qt build, and dataset. Record the revision and project size.
- Measure input-to-star, input-to-live-commit, database-copy lock time, package completion, and
  replacement count. Repeat with rating sort or filter enabled and while a publication runs.
- Measure journal bytes for the rating burst and for a mixed session with import and editor
  changes. Record the pinning cost and retained base size separately. Verify that publish count
  does not increase the number of private base copies.
- Target input-to-star p95 below 50 ms. Send 30 ratings at 100 ms intervals and one short burst of
  ten ratings. The short burst produces one publication when the writer starts idle. The
  continuous run starts by the maximum wait when the writer is free. All final values survive
  reopen. Record the total work and wait during Save Project and close.
- Verify on Windows and macOS that a failed save, a two-session last-writer sequence, and recovery
  after each crash point leave a valid package. Verify Linux with the supported test environment
  and report its result separately. Use existing package corruption and compatibility tests.
- Use a disposable test copy and isolated local workspace settings. Keep temporary files and
  measurements under `build/tmp/project-package-saves/`. Remove temporary files after verification.

Configure in the prescribed build tree. Build only the current phase's named targets. For example,
for PS3 on Windows PowerShell:

~~~powershell
cmd /c scripts\msvc_env.cmd --preset win_debug
cmd /c scripts\msvc_env.cmd --build --preset win_debug --parallel 4 --target AlbumBackendRatingTest LibraryMutationOperationsTest AutomationLibraryCommandsTest
$env:PATH = "$(Resolve-Path build/debug/vcpkg_installed/x64-windows/debug/bin);$env:PATH"
ctest --test-dir build/debug -N -R "RatingTests|LibraryMutationOperationsTest|AutomationLibraryCommandsTest"
ctest --test-dir build/debug -j 1 --output-on-failure -R "RatingTests|LibraryMutationOperationsTest|AutomationLibraryCommandsTest"
~~~

On macOS, configure `macos_debug` with `-DALCEDO_BUILD_TESTS=ON` and use the matching build
directory. Use `win_release` for Windows performance measurements. Record unbuilt targets and
unavailable platforms separately. Use C++ owner tests for save and lifecycle behavior. Use
the running application for input-to-star measurements. The full suite requires user initiation.

Use the same build commands for other phases with their named targets. Use `ctest -N -R` to
verify each selected test is registered. For example, select `ProjectPackageBackendTest`,
`ProjectTests`, `WelcomePreviewTests`, and `ApplicationCloseCoordinatorTest` for PS1. Select
each target prefix or fixture name. Use the phase's named behavior tests in the test report.

Before implementation, read current `AGENTS.md` and the planning, build, and QML skills that
apply. Keep each phase within 2,000 changed lines. If the source changes or a required owner
operation is missing, revise the phase before implementation proceeds.

### Completion records

For each phase, record the date, branch and revision, changed owners, success and failure call
chains, commands and exit codes, test totals, manual verification, and performance evidence.
