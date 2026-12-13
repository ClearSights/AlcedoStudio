//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "app/project_recovery_store.hpp"

#include <xxhash.h>

#include <QFile>
#include <QLockFile>
#include <QSaveFile>
#include <QStandardPaths>
#include <QUuid>
#include <QtEndian>
#include <algorithm>
#include <array>
#include <cerrno>
#include <iterator>
#include <stdexcept>
#include <system_error>
#include <utility>

#include "json.hpp"
#include "ui/alcedo_main/album_backend/path_utils.hpp"

#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

namespace alcedo {
namespace {

constexpr qint64 kHeaderBytes = 16;
constexpr qint64 kRatingBytes = 9;
constexpr char kJournalMagic[] = {'A', 'R', 'J', '1'};
using json                        = nlohmann::json;

using ui::album_util::PathToQString;

auto PathFromText(const std::string& text) -> std::filesystem::path {
  return ui::album_util::QStringToFsPath(
      QString::fromUtf8(text.data(), static_cast<qsizetype>(text.size())));
}

auto CanonicalPath(const std::filesystem::path& path) -> std::filesystem::path {
  return std::filesystem::weakly_canonical(std::filesystem::absolute(path));
}

auto SamePath(const std::filesystem::path& left, const std::filesystem::path& right) -> bool {
#ifdef _WIN32
  return PathToQString(left).compare(PathToQString(right), Qt::CaseInsensitive) == 0;
#else
  return left == right;
#endif
}

[[noreturn]] void FileError(const char* operation, const QFileDevice& file) {
  throw std::runtime_error(std::string(operation) + ": " + file.errorString().toStdString());
}

void FlushRecoveryFile(QFileDevice& file) {
  if (!file.flush()) {
    FileError("Cannot flush the local project recovery file", file);
  }
#ifdef _WIN32
  const auto synced = _commit(file.handle());
#else
  const auto synced = fsync(file.handle());
#endif
  if (synced != 0) {
    throw std::system_error(errno, std::generic_category(),
                            "Cannot durably flush the local project recovery file");
  }
}

auto SessionPrefix(const std::filesystem::path& path) -> std::string {
  auto key = PathToQString(path);
#ifdef _WIN32
  key = key.toCaseFolded();
#endif
  const auto bytes = key.toUtf8();
  return project_pack::FormatChecksum(XXH3_64bits(bytes.constData(), bytes.size())) + "-";
}

auto BasePath(const std::filesystem::path& root, uint64_t checksum) -> std::filesystem::path {
  return root / "bases" / (project_pack::FormatChecksum(checksum) + ".alcd");
}

auto HasEditorRecords(const std::filesystem::path& directory) -> bool {
  return std::filesystem::exists(directory) &&
         std::ranges::any_of(std::filesystem::directory_iterator(directory), [](const auto& file) {
           const auto name = file.path().filename().string();
           // A stopped atomic rewrite can leave a named temporary file beside the journal.
           // Only the installed journal and isolated copies can hold recoverable edits.
           return (name.ends_with(".mini-git.wal") ||
                   name.find(".mini-git.wal.isolated.") != std::string::npos) &&
                  file.is_regular_file() && file.file_size() != 0;
         });
}

auto LockRegistry(const std::filesystem::path& root) -> std::unique_ptr<QLockFile> {
  auto lock = std::make_unique<QLockFile>(PathToQString(root / "registry.lock"));
  lock->setStaleLockTime(0);
  if (!lock->tryLock(10000)) {
    throw std::runtime_error("Cannot lock the local project recovery directory");
  }
  return lock;
}

auto PublicationJson(const std::optional<ProjectRecoveryPublication>& value) -> json {
  if (!value) {
    return nullptr;
  }
  return {{"checksum", value->checksum}, {"offset", value->offset}};
}

auto ReadPublication(const json& data) -> std::optional<ProjectRecoveryPublication> {
  if (data.is_null()) {
    return std::nullopt;
  }
  return ProjectRecoveryPublication{data.at("checksum").get<uint64_t>(),
                                    data.at("offset").get<uint64_t>()};
}

auto ReadEntry(const std::filesystem::path& directory) -> ProjectRecoveryEntry {
  QFile file(PathToQString(directory / "session.json"));
  if (!file.open(QIODevice::ReadOnly) || file.size() > 65536) {
    FileError("Cannot read the local project recovery record", file);
  }
  const auto bytes = file.readAll();
  const auto value = json::parse(bytes.begin(), bytes.end());
  if (value.at("version").get<int>() != 1) {
    throw std::runtime_error("Unsupported local project recovery record version");
  }
  ProjectRecoveryEntry entry{directory, PathFromText(value.at("path").get<std::string>()),
                             value.at("uuid").get<std::string>()};
  if (!value.at("base").is_null()) {
    entry.base_checksum = value.at("base").get<uint64_t>();
  }
  entry.published = ReadPublication(value.at("published"));
  entry.prepared  = ReadPublication(value.at("prepared"));
  return entry;
}

/// Registry lock is held. Only the abandoned or retiring owner can remove its entry.
void RemoveEntry(const std::filesystem::path& root, const ProjectRecoveryEntry& entry) {
  std::filesystem::remove_all(entry.directory);
  if (!entry.base_checksum) {
    return;
  }
  for (const auto& dir : std::filesystem::directory_iterator(root / "sessions")) {
    if (dir.is_directory() && std::filesystem::exists(dir.path() / "session.json") &&
        ReadEntry(dir.path()).base_checksum == entry.base_checksum) {
      return;
    }
  }
  std::filesystem::remove(BasePath(root, *entry.base_checksum));
}

auto EncodeRecord(const ProjectRecoveryRecord& record) -> QByteArray {
  const auto size = record.payload.size();
  if (size < 1 || size > ProjectRecoveryRecord::kMaxPayloadBytes) {
    throw std::invalid_argument("Invalid project recovery record size");
  }
  switch (record.operation) {
    case ProjectRecoveryOperation::kRating:
      (void)ProjectRecoveryStore::DecodeRating(record.payload);
      break;
    case ProjectRecoveryOperation::kLibrary:
    case ProjectRecoveryOperation::kEditorCheckpoint:
    case ProjectRecoveryOperation::kMaskAsset:
    case ProjectRecoveryOperation::kCatalogue:
    case ProjectRecoveryOperation::kSemantic:
      break;
    default:
      throw std::invalid_argument("Unknown project recovery operation");
  }
  QByteArray frame(kHeaderBytes + 1 + size, Qt::Uninitialized);
  std::copy_n(kJournalMagic, sizeof(kJournalMagic), frame.data());
  qToLittleEndian<quint32>(static_cast<quint32>(1 + size), frame.data() + 4);
  auto* payload = frame.data() + kHeaderBytes;
  payload[0] = static_cast<char>(record.operation);
  std::copy_n(record.payload.constData(), size, payload + 1);
  qToLittleEndian<quint64>(XXH3_64bits(payload, 1 + size), frame.data() + 8);
  return frame;
}

/// Validate complete frames and every requested offset in one pass. A short final frame
/// cannot represent an acknowledged edit. A complete invalid frame is an error.
auto ReadJournal(const std::filesystem::path& path, uint64_t offset,
                 const ProjectRecoveryStore::ReplayRecord& apply,
                 std::array<uint64_t, 2> publication_offsets = {}) -> uint64_t {
  QFile file(PathToQString(path));
  if (!file.open(QIODevice::ReadOnly)) {
    FileError("Cannot open the project recovery journal", file);
  }
  const auto file_size = file.size();
  uint64_t boundary = 0;
  const std::array offsets{offset, publication_offsets[0], publication_offsets[1]};
  while (!file.atEnd()) {
    const auto header = file.read(kHeaderBytes);
    if (header.size() < kHeaderBytes) {
      break;
    }
    const auto size = qFromLittleEndian<quint32>(header.constData() + 4);
    if (!std::equal(std::begin(kJournalMagic), std::end(kJournalMagic), header.constData()) ||
        size <= 1 || size > ProjectRecoveryRecord::kMaxPayloadBytes + 1) {
      throw std::runtime_error("Invalid project recovery journal header");
    }
    if (file_size - file.pos() < size) {
      break;
    }
    auto payload = file.read(size);
    const auto checksum = qFromLittleEndian<quint64>(header.constData() + 8);
    if (payload.size() != size || XXH3_64bits(payload.constData(), size) != checksum) {
      throw std::runtime_error("Invalid or corrupt project recovery journal record");
    }
    const auto operation = static_cast<ProjectRecoveryOperation>(static_cast<uint8_t>(payload[0]));
    payload.remove(0, 1);
    switch (operation) {
      case ProjectRecoveryOperation::kRating:
        (void)ProjectRecoveryStore::DecodeRating(payload);
        break;
      case ProjectRecoveryOperation::kLibrary:
      case ProjectRecoveryOperation::kEditorCheckpoint:
      case ProjectRecoveryOperation::kMaskAsset:
      case ProjectRecoveryOperation::kCatalogue:
      case ProjectRecoveryOperation::kSemantic:
        break;
      default:
        throw std::runtime_error("Unknown project recovery operation");
    }
    const auto next = static_cast<uint64_t>(file.pos());
    if (std::ranges::any_of(offsets, [&](uint64_t value) { return boundary < value && value < next; })) {
      throw std::runtime_error("Project recovery offset falls inside a journal record");
    }
    if (boundary >= offset && apply) {
      apply({operation, std::move(payload)});
    }
    boundary = next;
  }
  if (file.error() != QFileDevice::NoError) {
    FileError("Cannot read the project recovery journal", file);
  }
  if (std::ranges::any_of(offsets, [&](uint64_t value) { return value > boundary; })) {
    throw std::runtime_error("Project recovery offset is past the durable journal");
  }
  return boundary;
}

}  // namespace

auto ProjectRecoveryStore::DefaultRoot() -> std::filesystem::path {
  const auto local = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
  if (local.isEmpty()) {
    throw std::runtime_error("No local application data directory for project recovery");
  }
  return std::filesystem::path(local.toStdWString()) / "project-recovery";
}

ProjectRecoveryStore::ProjectRecoveryStore(std::filesystem::path root, ProjectRecoveryEntry entry,
                                           project_pack::ProjectWorkspaceLock lock)
    : root_(std::move(root)), entry_(std::move(entry)), owner_(std::move(lock)) {}

auto ProjectRecoveryStore::Create(const std::filesystem::path& root,
                                  const std::filesystem::path& package, std::string uuid,
                                  std::filesystem::path   staged_base,
                                  std::optional<uint64_t> base_checksum)
    -> std::shared_ptr<ProjectRecoveryStore> {
  if (base_checksum.has_value() != !staged_base.empty() || uuid.empty()) {
    throw std::invalid_argument("Invalid project recovery base");
  }
  std::filesystem::create_directories(root / "bases");
  const auto registry  = LockRegistry(root);
  const auto canonical = CanonicalPath(package);
  const auto id        = QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString();
  const auto dir       = root / "sessions" / (SessionPrefix(canonical) + id);
  std::filesystem::create_directories(dir);
  project_pack::ProjectWorkspaceLock owner;
  QString                            error;
  if (!owner.Acquire(dir, &error)) {
    throw std::runtime_error(error.toStdString());
  }
  ProjectRecoveryEntry entry{dir, canonical, std::move(uuid), base_checksum};
  if (base_checksum) {
    entry.published = ProjectRecoveryPublication{*base_checksum, 0};
    const auto base = BasePath(root, *base_checksum);
    if (!std::filesystem::exists(base)) {
      std::filesystem::rename(staged_base, base);
    }
  }
  auto store = std::shared_ptr<ProjectRecoveryStore>(
      new ProjectRecoveryStore(root, std::move(entry), std::move(owner)));
  QFile journal(PathToQString(store->journal_path()));
  if (!journal.open(QIODevice::WriteOnly | QIODevice::NewOnly)) {
    FileError("Cannot create the local project recovery journal", journal);
  }
  FlushRecoveryFile(journal);
  store->WriteEntry(store->entry_);
  return store;
}

auto ProjectRecoveryStore::Discover(const std::filesystem::path& root,
                                    const std::filesystem::path& package)
    -> std::vector<ProjectRecoveryEntry> {
  if (!std::filesystem::exists(root / "sessions")) {
    return {};
  }
  const auto                        registry = LockRegistry(root);
  const auto                        wanted   = CanonicalPath(package);
  std::vector<ProjectRecoveryEntry> entries;
  const auto                        prefix = SessionPrefix(wanted);
  for (const auto& dir : std::filesystem::directory_iterator(root / "sessions")) {
    if (!dir.is_directory() || !dir.path().filename().string().starts_with(prefix) ||
        !std::filesystem::exists(dir.path() / "session.json")) {
      continue;
    }
    project_pack::ProjectWorkspaceLock owner;
    if (!owner.Acquire(dir.path(), nullptr)) {
      continue;
    }
    auto entry = ReadEntry(dir.path());
    if (!SamePath(entry.package_path, wanted)) {
      continue;
    }
    if (std::filesystem::file_size(entry.directory / "edits.journal") > 0 ||
        HasEditorRecords(entry.directory / "editor-journal")) {
      entries.push_back(std::move(entry));
    } else {
      owner.Release();
      RemoveEntry(root, entry);
    }
  }
  return entries;
}

auto ProjectRecoveryStore::Open(const std::filesystem::path& root,
                                const ProjectRecoveryEntry&  candidate)
    -> std::shared_ptr<ProjectRecoveryStore> {
  auto registry = LockRegistry(root);
  auto entry    = ReadEntry(candidate.directory);
  if (!SamePath(candidate.package_path, entry.package_path) ||
      candidate.project_uuid != entry.project_uuid) {
    throw std::runtime_error("The selected project recovery entry changed");
  }
  project_pack::ProjectWorkspaceLock owner;
  QString                            error;
  if (!owner.Acquire(entry.directory, &error)) {
    throw std::runtime_error(error.toStdString());
  }
  auto store = std::shared_ptr<ProjectRecoveryStore>(
      new ProjectRecoveryStore(root, std::move(entry), std::move(owner)));
  registry.reset();
  const auto offset_of = [](const std::optional<ProjectRecoveryPublication>& record) {
    return record ? record->offset : 0;
  };
  store->durable_offset_ = ReadJournal(store->journal_path(), 0, {},
      {offset_of(store->entry_.published), offset_of(store->entry_.prepared)});
  QFile journal(PathToQString(store->journal_path()));
  if (!journal.open(QIODevice::ReadWrite | QIODevice::ExistingOnly)) {
    FileError("Cannot open the project recovery journal", journal);
  }
  if (journal.size() == static_cast<qint64>(store->durable_offset_)) {
    return store;
  }
  if (!journal.resize(static_cast<qint64>(store->durable_offset_))) {
    FileError("Cannot discard an interrupted final journal frame", journal);
  }
  FlushRecoveryFile(journal);
  return store;
}

auto ProjectRecoveryStore::SelectInput(std::optional<uint64_t> disk_checksum) const
    -> ProjectRecoveryInput {
  std::lock_guard lock(mutex_);
  if (disk_checksum && entry_.prepared && entry_.prepared->checksum == *disk_checksum) {
    return {entry_.package_path, entry_.prepared->offset, false};
  }
  if (disk_checksum && entry_.published && entry_.published->checksum == *disk_checksum) {
    return {entry_.package_path, entry_.published->offset, false};
  }
  if (disk_checksum && entry_.base_checksum == disk_checksum) {
    return {entry_.package_path, 0, false};
  }
  const bool conflict =
      disk_checksum.has_value() || entry_.base_checksum.has_value() || entry_.published.has_value();
  return {entry_.base_checksum ? BasePath(root_, *entry_.base_checksum) : std::filesystem::path{},
          0, conflict};
}

void ProjectRecoveryStore::AdoptVerifiedPublication(std::optional<uint64_t> checksum) {
  std::lock_guard lock(mutex_);
  if (checksum && entry_.prepared && entry_.prepared->checksum == *checksum) {
    entry_.published = entry_.prepared;
    entry_.prepared.reset();
    WriteEntry(entry_);
  }
}

auto ProjectRecoveryStore::journal_path() const -> std::filesystem::path {
  return entry_.directory / "edits.journal";
}

auto ProjectRecoveryStore::editor_journal_directory() const -> std::filesystem::path {
  return entry_.directory / "editor-journal";
}

ProjectRecoveryStore::ImportLease::ImportLease(std::shared_ptr<ProjectRecoveryStore> owner)
    : owner_(std::move(owner)) {
  std::lock_guard lock(owner_->import_mutex_);
  ++owner_->imports_in_progress_;
}

ProjectRecoveryStore::ImportLease::~ImportLease() { Finish(false); }

void ProjectRecoveryStore::ImportLease::Finish(bool storage_settled) {
  {
    std::lock_guard lock(owner_->import_mutex_);
    if (finished_) {
      return;
    }
    finished_ = true;
    owner_->import_incomplete_ |= !storage_settled;
    --owner_->imports_in_progress_;
  }
  owner_->imports_finished_.notify_all();
}

auto ProjectRecoveryStore::BeginImport(std::shared_ptr<ProjectRecoveryStore> owner)
    -> std::shared_ptr<ImportLease> {
  return std::shared_ptr<ImportLease>(new ImportLease(std::move(owner)));
}

void ProjectRecoveryStore::WithImportsSettled(const Mutation&          prepare_and_capture,
                                              const std::atomic<bool>* stop) {
  std::unique_lock lock(import_mutex_);
  imports_finished_.wait(
      lock, [this, stop] { return imports_in_progress_ == 0 || (stop && stop->load()); });
  if (stop && stop->load()) {
    throw std::runtime_error("The project package writer is stopping.");
  }
  if (import_incomplete_) {
    throw std::runtime_error(
        "An import did not finish writing to storage. Reopen the project to recover its saved "
        "changes.");
  }
  prepare_and_capture();
}

void ProjectRecoveryStore::WakeCaptureWaiters() {
  std::lock_guard lock(import_mutex_);
  imports_finished_.notify_all();
}

void ProjectRecoveryStore::RequireReady() const {
  if (!pending_.isEmpty()) {
    throw std::runtime_error("Retry the failed project recovery journal write before continuing");
  }
}

void ProjectRecoveryStore::CommitRating(ProjectRatingRecoveryRecord record,
                                        const Mutation& mutation) {
  QByteArray payload(kRatingBytes, Qt::Uninitialized);
  qToLittleEndian<quint64>(record.image_id, payload.data());
  payload[8] = static_cast<char>(record.rating);
  Commit({ProjectRecoveryOperation::kRating, std::move(payload)}, mutation);
}

void ProjectRecoveryStore::Commit(const ProjectRecoveryRecord& record, const Mutation& mutation) {
  auto frame = EncodeRecord(record);
  std::lock_guard lock(mutex_);
  RequireReady();
  mutation();
  FlushCommittedRecord(std::move(frame));
}

void ProjectRecoveryStore::CommitGenerated(const CommittedRecord& mutation) {
  std::lock_guard lock(mutex_);
  RequireReady();
  if (auto record = mutation()) {
    FlushCommittedRecord(EncodeRecord(*record));
  }
}

void ProjectRecoveryStore::FlushCommittedRecord(QByteArray frame) {
  pending_ = std::move(frame);
  try {
    AppendPending();
  } catch (const std::exception& error) {
    throw ProjectRecoveryWriteFailed(std::string("Retry Save Project to finish the local journal write. ") +
                                     error.what());
  }
}

void ProjectRecoveryStore::AppendPending() {
  QFile      file(PathToQString(journal_path()));
  const auto boundary = static_cast<qint64>(durable_offset_);
  if (!file.open(QIODevice::ReadWrite | QIODevice::ExistingOnly) || file.size() < boundary ||
      !file.seek(boundary)) {
    FileError("Cannot open the recovery journal at its durable offset", file);
  }
  const auto suffix = file.read(pending_.size() + 1);
  if (file.error() != QFileDevice::NoError || !pending_.startsWith(suffix)) {
    throw std::runtime_error("Project recovery journal changed during append");
  }
  if (suffix.size() < pending_.size()) {
    if (!file.seek(boundary + suffix.size()) ||
        file.write(pending_.constData() + suffix.size(), pending_.size() - suffix.size()) !=
            pending_.size() - suffix.size()) {
      FileError("Cannot append a project recovery record", file);
    }
  }
  FlushRecoveryFile(file);
  durable_offset_ += static_cast<uint64_t>(pending_.size());
  pending_.clear();
  if (durable_observer_) {
    durable_observer_();
  }
}

void ProjectRecoveryStore::ObserveDurableChanges(Mutation observer) {
  std::lock_guard lock(mutex_);
  durable_observer_ = std::move(observer);
  if (durable_observer_ && durable_offset_ > (entry_.published ? entry_.published->offset : 0)) {
    durable_observer_();
  }
}

void ProjectRecoveryStore::RetryAppend() {
  std::lock_guard lock(mutex_);
  if (!pending_.isEmpty()) {
    AppendPending();
  }
}

auto ProjectRecoveryStore::Capture(const Mutation& capture) -> uint64_t {
  std::lock_guard lock(mutex_);
  RequireReady();
  capture();
  return durable_offset_;
}

void ProjectRecoveryStore::WriteEntry(const ProjectRecoveryEntry& entry) const {
  const json data{{"version", 1},
                  {"path", PathToQString(entry.package_path).toUtf8().toStdString()},
                  {"uuid", entry.project_uuid},
                  {"base", entry.base_checksum ? json(*entry.base_checksum) : json(nullptr)},
                  {"published", PublicationJson(entry.published)},
                  {"prepared", PublicationJson(entry.prepared)}};
  const auto bytes = data.dump();
  QSaveFile  file(PathToQString(entry.directory / "session.json"));
  if (!file.open(QIODevice::WriteOnly) ||
      file.write(bytes.data(), static_cast<qint64>(bytes.size())) !=
          static_cast<qint64>(bytes.size())) {
    FileError("Cannot write the local project recovery record", file);
  }
  FlushRecoveryFile(file);
  if (!file.commit()) {
    FileError("Cannot update the local project recovery record", file);
  }
}

void ProjectRecoveryStore::RecordPrepared(ProjectRecoveryPublication publication) {
  std::lock_guard lock(mutex_);
  RequireReady();
  if (publication.offset > durable_offset_) {
    throw std::runtime_error("Package capture offset exceeds the durable recovery journal");
  }
  const auto previous = std::exchange(entry_.prepared, publication);
  try {
    WriteEntry(entry_);
  } catch (...) {
    entry_.prepared = previous;
    throw;
  }
}

void ProjectRecoveryStore::RecordPublished(ProjectRecoveryPublication publication) {
  std::lock_guard lock(mutex_);
  if (entry_.prepared != publication) {
    throw std::runtime_error("Published package does not match the prepared recovery record");
  }
  // The package already replaced the old file. Retain this identity in memory even if
  // writing the record fails, so another save cannot erase the last published identity.
  entry_.published = publication;
  entry_.prepared.reset();
  WriteEntry(entry_);
}

auto ProjectRecoveryStore::DecodeRating(const QByteArray& payload) -> ProjectRatingRecoveryRecord {
  if (payload.size() != kRatingBytes) {
    throw std::runtime_error("Invalid rating recovery record size");
  }
  const auto id = qFromLittleEndian<quint64>(payload.constData());
  const auto rating = static_cast<uint8_t>(payload[8]);
  if (id == 0 || rating > 5) {
    throw std::runtime_error("Invalid rating recovery record");
  }
  return {id, rating};
}

void ProjectRecoveryStore::Replay(uint64_t offset, const ReplayRating& apply) const {
  ReplayRecords(offset, [&apply](const ProjectRecoveryRecord& record) {
    if (record.operation == ProjectRecoveryOperation::kRating && apply) {
      apply(DecodeRating(record.payload));
    }
  });
}

void ProjectRecoveryStore::ReplayRecords(uint64_t offset, const ReplayRecord& apply) const {
  std::lock_guard lock(mutex_);
  (void)ReadJournal(journal_path(), offset, apply);
}

void ProjectRecoveryStore::Retire(bool recovered_copy) {
  std::lock_guard lock(mutex_);
  if (!owner_.held() ||
      (!recovered_copy && (!pending_.isEmpty() || HasEditorRecords(editor_journal_directory()) ||
                           (durable_offset_ > 0 &&
                            (!entry_.published || entry_.published->offset != durable_offset_))))) {
    return;
  }
  const auto registry = LockRegistry(root_);
  owner_.Release();
  RemoveEntry(root_, entry_);
}

}  // namespace alcedo
