#include "pm/vfs/drive/write_stage.hpp"

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdio>
#include <fstream>
#include <limits>
#include <random>
#include <sstream>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace pm::vfs::drive {
namespace {

std::string make_op_id()
{
    static thread_local std::mt19937_64 rng{std::random_device{}()};
    std::uniform_int_distribution<std::uint64_t> dist;
    std::ostringstream oss;
    oss << std::hex << dist(rng) << dist(rng);
    return oss.str();
}

[[nodiscard]] bool op_id_ok(std::string_view id)
{
    if (id.empty() || id.size() > 64)
        return false;
    for (unsigned char c : id) {
        const bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')
            || (c >= 'A' && c <= 'F');
        if (!hex)
            return false;
    }
    return true;
}

[[nodiscard]] bool flush_file_handle(const std::filesystem::path& path)
{
#if defined(_WIN32)
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    const BOOL ok = FlushFileBuffers(h);
    CloseHandle(h);
    return ok != FALSE;
#else
    const int fd = ::open(path.c_str(), O_RDWR);
    if (fd < 0)
        return false;
    const int rc = ::fsync(fd);
    ::close(fd);
    return rc == 0;
#endif
}

[[nodiscard]] bool path_under(const std::filesystem::path& root,
                              const std::filesystem::path& candidate)
{
    std::error_code ec;
    const auto a = std::filesystem::weakly_canonical(root, ec);
    if (ec || a.empty())
        return false;
    const auto b = std::filesystem::weakly_canonical(candidate, ec);
    if (ec || b.empty())
        return false;
    auto ai = a.begin();
    auto bi = b.begin();
    for (; ai != a.end() && bi != b.end(); ++ai, ++bi) {
        if (*ai != *bi)
            return false;
    }
    return ai == a.end();
}

[[nodiscard]] nlohmann::json record_to_json(const JournalRecord& r)
{
    nlohmann::json j = {
        {"schema_version", r.schema_version},
        {"operation_id", r.operation_id},
        {"mount_id", r.mount_id},
        {"uri", r.uri},
        {"drive_path", r.drive_path},
        {"state", write_state_name(r.state)},
        {"size", r.size},
        {"session_id", r.session_id},
        {"authorization_epoch", r.authorization_epoch},
        {"create_only", r.create_only},
        {"error", r.error},
        {"opened",
         {{"size_known", r.opened.size_known},
          {"mtime_known", r.opened.mtime_known},
          {"expected_exists", r.opened.expected_exists}}},
    };
    if (r.opened.size_known && r.opened.size)
        j["opened"]["size"] = *r.opened.size;
    if (r.opened.mtime_known && r.opened.mtime_ms)
        j["opened"]["mtime_ms"] = *r.opened.mtime_ms;
    return j;
}

[[nodiscard]] bool record_from_json(const nlohmann::json& j, JournalRecord& out, std::string& err)
{
    if (!j.is_object()) {
        err = "journal is not an object";
        return false;
    }
    out = {};
    out.schema_version = j.value("schema_version", 1u);
    out.operation_id = j.value("operation_id", std::string{});
    out.mount_id = j.value("mount_id", std::string{});
    out.uri = j.value("uri", std::string{});
    out.drive_path = j.value("drive_path", std::string{});
    out.session_id = j.value("session_id", 0ull);
    out.authorization_epoch = j.value("authorization_epoch", 0ull);
    out.create_only = j.value("create_only", false);
    out.error = j.value("error", std::string{});
    out.size = j.value("size", 0ull);
    const auto state = j.value("state", std::string{});
    if (state == "dirty")
        out.state = WriteState::Dirty;
    else if (state == "staged")
        out.state = WriteState::Staged;
    else if (state == "uploading")
        out.state = WriteState::Uploading;
    else if (state == "commit_unknown")
        out.state = WriteState::CommitUnknown;
    else if (state == "committed")
        out.state = WriteState::Committed;
    else if (state == "conflict")
        out.state = WriteState::Conflict;
    else if (state == "blocked")
        out.state = WriteState::Blocked;
    else if (state == "failed")
        out.state = WriteState::Failed;
    else {
        err = "unknown journal state";
        return false;
    }
    if (j.contains("opened") && j["opened"].is_object()) {
        const auto& o = j["opened"];
        out.opened.size_known = o.value("size_known", false);
        out.opened.mtime_known = o.value("mtime_known", false);
        out.opened.expected_exists = o.value("expected_exists", false);
        if (o.contains("size") && o["size"].is_number_unsigned())
            out.opened.size = o["size"].get<std::uint64_t>();
        else if (o.contains("size") && o["size"].is_number_integer()
                 && o["size"].get<std::int64_t>() >= 0)
            out.opened.size = static_cast<std::uint64_t>(o["size"].get<std::int64_t>());
        if (o.contains("mtime_ms") && o["mtime_ms"].is_number_integer())
            out.opened.mtime_ms = o["mtime_ms"].get<std::int64_t>();
        if (!out.opened.expected_exists
            && (out.opened.size_known || out.opened.mtime_known) && !out.create_only)
            out.opened.expected_exists = true;
    }
    if (out.schema_version != JournalRecord::k_schema_version) {
        err = "journal schema";
        return false;
    }
    if (!op_id_ok(out.operation_id)) {
        err = "invalid operation id";
        return false;
    }
    if (out.uri.empty()) {
        err = "journal uri";
        return false;
    }
    if (out.opened.size_known && !out.opened.size) {
        err = "journal size flag";
        return false;
    }
    if (out.opened.mtime_known && !out.opened.mtime_ms) {
        err = "journal mtime flag";
        return false;
    }
    return true;
}

[[nodiscard]] bool atomic_write_json(const std::filesystem::path& dest, const nlohmann::json& doc,
                                     std::string& err)
{
    std::error_code ec;
    auto tmp = dest;
    tmp += "."
        + std::to_string(static_cast<unsigned long long>(
              std::chrono::steady_clock::now().time_since_epoch().count()))
        + ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) {
            err = "journal temp open failed";
            return false;
        }
        out << doc.dump() << '\n';
        out.flush();
        if (!out) {
            std::filesystem::remove(tmp, ec);
            err = "journal temp write failed";
            return false;
        }
    }
    if (!flush_file_handle(tmp)) {
        // Best-effort: still try publish; some FS reject FlushFileBuffers.
    }
    std::filesystem::rename(tmp, dest, ec);
    if (ec) {
        std::filesystem::remove(tmp, ec);
        err = "journal publish failed";
        return false;
    }
    (void)flush_file_handle(dest);
    return true;
}

} // namespace

const char* write_state_name(WriteState s) noexcept
{
    switch (s) {
    case WriteState::Dirty:
        return "dirty";
    case WriteState::Staged:
        return "staged";
    case WriteState::Uploading:
        return "uploading";
    case WriteState::CommitUnknown:
        return "commit_unknown";
    case WriteState::Committed:
        return "committed";
    case WriteState::Conflict:
        return "conflict";
    case WriteState::Blocked:
        return "blocked";
    case WriteState::Failed:
        return "failed";
    }
    return "unknown";
}

DriveWriteLayout DriveWriteLayout::under(const std::filesystem::path& config_dir)
{
    DriveWriteLayout L;
    L.root = config_dir / "vfs" / "drive";
    L.cache_read = L.root / "cache" / "read";
    L.cache_write = L.root / "cache" / "write";
    L.journal_pending = L.root / "journal" / "pending";
    return L;
}

bool DriveWriteLayout::ensure(std::string& err) const
{
    std::error_code ec;
    for (const auto& p : {root, cache_read, cache_write, journal_pending}) {
        std::filesystem::create_directories(p, ec);
        if (ec) {
            err = ec.message();
            return false;
        }
    }
    return true;
}

bool WriteStage::writable_state(std::string& err) const
{
    switch (record_.state) {
    case WriteState::Dirty:
    case WriteState::Staged:
        return true;
    case WriteState::Uploading:
    case WriteState::CommitUnknown:
    case WriteState::Committed:
    case WriteState::Conflict:
    case WriteState::Blocked:
    case WriteState::Failed:
        err = "stage is not writable in this state";
        return false;
    }
    err = "stage is not writable in this state";
    return false;
}

std::optional<WriteStage> WriteStage::create(const DriveWriteLayout& layout, JournalRecord seed,
                                             std::string& err, bool publish_journal)
{
    if (!layout.ensure(err))
        return std::nullopt;
    if (seed.operation_id.empty())
        seed.operation_id = make_op_id();
    if (!op_id_ok(seed.operation_id)) {
        err = "invalid operation id";
        return std::nullopt;
    }
    seed.schema_version = JournalRecord::k_schema_version;
    seed.stage_path = layout.cache_write / (seed.operation_id + ".stage");
    seed.state = WriteState::Dirty;
    if (seed.create_only)
        seed.opened.expected_exists = false;
    else if (seed.opened.expected_exists || seed.opened.size_known || seed.opened.mtime_known)
        seed.opened.expected_exists = true;

    std::error_code ec;
    if (std::filesystem::exists(seed.stage_path, ec)) {
        err = "stage already exists for operation id";
        return std::nullopt;
    }
    {
        std::ofstream out(seed.stage_path, std::ios::binary | std::ios::out);
        if (!out) {
            err = "could not create stage file";
            return std::nullopt;
        }
    }

    WriteStage stage;
    stage.record_ = std::move(seed);
    stage.layout_cache_write_ = layout.cache_write;
    stage.journal_path_ = layout.journal_pending / (stage.record_.operation_id + ".json");
    if (publish_journal && !stage.persist_journal_now(err)) {
        std::filesystem::remove(stage.record_.stage_path, ec);
        return std::nullopt;
    }
    return stage;
}

bool WriteStage::note_seeded(std::uint64_t size, std::string& err)
{
    record_.size = size;
    record_.state = WriteState::Dirty;
    if (persist_journal_now(err))
        return true;
    record_.size = 0;
    return false;
}

bool WriteStage::write_at(std::uint64_t offset, const void* data, std::size_t n, std::string& err)
{
    if (!data && n > 0) {
        err = "null write buffer";
        return false;
    }
    if (!writable_state(err))
        return false;
    if (n > 0 && offset > std::numeric_limits<std::uint64_t>::max() - n) {
        err = "write overflow";
        return false;
    }
    if (offset > static_cast<std::uint64_t>(std::numeric_limits<std::streamoff>::max())) {
        err = "offset out of range";
        return false;
    }
    std::fstream out(record_.stage_path, std::ios::binary | std::ios::in | std::ios::out);
    if (!out) {
        err = "open stage failed";
        return false;
    }
    out.seekp(static_cast<std::streamoff>(offset), std::ios::beg);
    if (!out) {
        err = "seek failed";
        return false;
    }
    if (n > 0)
        out.write(static_cast<const char*>(data), static_cast<std::streamsize>(n));
    out.flush();
    if (!out) {
        err = "write failed";
        return false;
    }
    const auto end = offset + n;
    if (end > record_.size)
        record_.size = end;
    record_.state = WriteState::Dirty;
    dirty_since_checkpoint_ += n;
    if (dirty_since_checkpoint_ >= k_checkpoint_bytes)
        return persist_journal_now(err);
    return true;
}

bool WriteStage::adopt(std::uint64_t session_id, std::uint64_t authorization_epoch,
                       const OpenedVersion& opened, bool create_only, std::string& err)
{
    if (session_id) {
        if (record_.session_id && record_.session_id != session_id) {
            err = "write session";
            return false;
        }
        record_.session_id = session_id;
    }
    if (authorization_epoch) {
        if (record_.authorization_epoch && record_.authorization_epoch != authorization_epoch) {
            err = "authorization epoch";
            return false;
        }
        record_.authorization_epoch = authorization_epoch;
    }
    if (create_only) {
        if (record_.opened.expected_exists) {
            err = "create_only conflicts with expected existing object";
            return false;
        }
        record_.create_only = true;
        record_.opened.expected_exists = false;
    }
    // First observe wins — do not rebase expected version onto a newer remote.
    if (!record_.opened.size_known && !record_.opened.mtime_known
        && (opened.size_known || opened.mtime_known || opened.expected_exists)) {
        record_.opened = opened;
        if (record_.create_only)
            record_.opened.expected_exists = false;
        else if (opened.expected_exists || opened.size_known || opened.mtime_known)
            record_.opened.expected_exists = true;
    }
    return persist_journal_now(err);
}

bool WriteStage::set_size(std::uint64_t size, std::string& err)
{
    if (!writable_state(err))
        return false;
    std::error_code ec;
    std::filesystem::resize_file(record_.stage_path, size, ec);
    if (ec) {
        err = ec.message();
        return false;
    }
    record_.size = size;
    record_.state = WriteState::Dirty;
    return persist_journal_now(err);
}

bool WriteStage::mark(WriteState next, std::string& err)
{
    // Narrow transition matrix — prevent silent rebases through Conflict/Failed.
    const auto cur = record_.state;
    auto ok = false;
    switch (cur) {
    case WriteState::Dirty:
        ok = next == WriteState::Staged || next == WriteState::Dirty || next == WriteState::Failed
            || next == WriteState::Blocked;
        break;
    case WriteState::Staged:
        ok = next == WriteState::Uploading || next == WriteState::Dirty || next == WriteState::Failed
            || next == WriteState::Blocked || next == WriteState::Staged;
        break;
    case WriteState::Uploading:
        ok = next == WriteState::Committed || next == WriteState::Conflict
            || next == WriteState::Failed || next == WriteState::CommitUnknown;
        break;
    case WriteState::CommitUnknown:
        // Matching length is not a receipt. Replay and retirement stay closed.
        ok = false;
        break;
    case WriteState::Conflict:
    case WriteState::Failed:
    case WriteState::Blocked:
        ok = next == cur;
        break;
    case WriteState::Committed:
        ok = next == WriteState::Committed;
        break;
    }
    if (!ok) {
        err = "invalid write state transition";
        return false;
    }
    record_.state = next;
    if (persist_journal_now(err))
        return true;
    record_.state = cur;
    return false;
}

bool WriteStage::finish_commit(std::string& err)
{
    if (!mark(WriteState::Committed, err))
        return false;
    std::error_code ec;
    std::filesystem::remove(record_.stage_path, ec);
    if (!ec)
        std::filesystem::remove(journal_path_, ec);
    return true; // publication was acknowledged, even if cleanup failed
}

bool WriteStage::checkpoint(std::string& err)
{
    return persist_journal_now(err);
}

bool WriteStage::persist_journal(std::string& err) const
{
    return persist_journal_now(err);
}

bool WriteStage::persist_journal_now(std::string& err) const
{
    if (journal_path_.empty()) {
        err = "journal path missing";
        return false;
    }
    if (!atomic_write_json(journal_path_, record_to_json(record_), err))
        return false;
    dirty_since_checkpoint_ = 0;
    return true;
}

bool WriteStage::commit_replace(const std::filesystem::path& dest, std::string& err)
{
    if (!writable_state(err)) {
        return false;
    }
    std::error_code ec;
    const auto dest_status = std::filesystem::symlink_status(dest, ec);
    if (ec && ec != std::errc::no_such_file_or_directory) {
        record_.state = WriteState::Failed;
        record_.error = ec.message();
        (void)persist_journal_now(err);
        err = record_.error;
        return false;
    }
    const bool dest_exists = std::filesystem::exists(dest_status);
    if (!dest_exists && record_.opened.expected_exists && !record_.create_only) {
        record_.state = WriteState::Conflict;
        record_.error = "destination disappeared";
        (void)persist_journal_now(err);
        err = record_.error;
        return false;
    }
    if (record_.create_only && dest_exists) {
        record_.state = WriteState::Conflict;
        record_.error = "create_only destination exists";
        (void)persist_journal_now(err);
        err = record_.error;
        return false;
    }
    if (dest_exists && !record_.create_only) {
        if (record_.opened.size_known) {
            const auto sz = std::filesystem::file_size(dest, ec);
            if (ec || !record_.opened.size || sz != *record_.opened.size) {
                record_.state = WriteState::Conflict;
                record_.error = "destination size changed";
                (void)persist_journal_now(err);
                err = record_.error;
                return false;
            }
        }
        if (record_.opened.mtime_known && record_.opened.mtime_ms) {
            const auto ft = std::filesystem::last_write_time(dest, ec);
            if (ec) {
                record_.state = WriteState::Conflict;
                record_.error = "destination mtime unreadable";
                (void)persist_journal_now(err);
                err = record_.error;
                return false;
            }
            const auto sctp = std::chrono::clock_cast<std::chrono::system_clock>(ft);
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                sctp.time_since_epoch())
                                .count();
            if (ms != *record_.opened.mtime_ms) {
                record_.state = WriteState::Conflict;
                record_.error = "destination mtime changed";
                (void)persist_journal_now(err);
                err = record_.error;
                return false;
            }
        }
    }
    record_.state = WriteState::Uploading;
    if (!persist_journal_now(err))
        return false;

    const auto parent = dest.parent_path();
    if (!parent.empty() && !std::filesystem::is_directory(parent, ec)) {
        // Do not auto-create missing parents — that hides deleted directories.
        record_.state = WriteState::Failed;
        record_.error = "destination parent missing";
        (void)persist_journal_now(err);
        err = record_.error;
        return false;
    }

    // Unique exclusive temp on the destination filesystem.
    auto commit_tmp = dest;
    commit_tmp += "." + record_.operation_id + ".tanit-commit";
    if (std::filesystem::exists(commit_tmp, ec)) {
        record_.state = WriteState::Failed;
        record_.error = "commit temp already exists";
        (void)persist_journal_now(err);
        err = record_.error;
        return false;
    }
    std::filesystem::copy_file(record_.stage_path, commit_tmp,
                               std::filesystem::copy_options::none, ec);
    if (ec) {
        std::filesystem::remove(commit_tmp, ec);
        record_.state = WriteState::Failed;
        record_.error = ec.message();
        (void)persist_journal_now(err);
        err = record_.error;
        return false;
    }
    (void)flush_file_handle(commit_tmp);

    // Revalidate immediately before publish (TOCTOU window still exists vs external writers).
    if (record_.create_only && std::filesystem::exists(dest, ec) && !ec) {
        std::filesystem::remove(commit_tmp, ec);
        record_.state = WriteState::Conflict;
        record_.error = "create_only destination exists";
        (void)persist_journal_now(err);
        err = record_.error;
        return false;
    }
    if (dest_exists && !record_.create_only && record_.opened.size_known) {
        const auto sz = std::filesystem::file_size(dest, ec);
        if (ec || !record_.opened.size || sz != *record_.opened.size) {
            std::filesystem::remove(commit_tmp, ec);
            record_.state = WriteState::Conflict;
            record_.error = "destination size changed";
            (void)persist_journal_now(err);
            err = record_.error;
            return false;
        }
    }

#if defined(_WIN32)
    if (record_.create_only) {
        // Prefer no-replace: MoveFileEx without REPLACE fails if dest exists.
        if (!MoveFileExW(commit_tmp.c_str(), dest.c_str(), 0)) {
            std::filesystem::remove(commit_tmp, ec);
            if (GetLastError() == ERROR_ALREADY_EXISTS) {
                record_.state = WriteState::Conflict;
                record_.error = "create_only destination exists";
            } else {
                record_.state = WriteState::Failed;
                record_.error = "replace failed";
            }
            (void)persist_journal_now(err);
            err = record_.error;
            return false;
        }
    } else {
        if (!MoveFileExW(commit_tmp.c_str(), dest.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            std::filesystem::remove(commit_tmp, ec);
            record_.state = WriteState::Failed;
            record_.error = "replace failed";
            (void)persist_journal_now(err);
            err = record_.error;
            return false;
        }
    }
#else
    if (record_.create_only) {
        if (::link(commit_tmp.c_str(), dest.c_str()) != 0) {
            std::filesystem::remove(commit_tmp, ec);
            record_.state = WriteState::Conflict;
            record_.error = "create_only destination exists";
            (void)persist_journal_now(err);
            err = record_.error;
            return false;
        }
        std::filesystem::remove(commit_tmp, ec);
    } else {
        std::filesystem::rename(commit_tmp, dest, ec);
        if (ec) {
            std::filesystem::remove(commit_tmp, ec);
            record_.state = WriteState::Failed;
            record_.error = "replace failed";
            (void)persist_journal_now(err);
            err = record_.error;
            return false;
        }
    }
#endif

    return finish_commit(err);
}

std::vector<WriteIssue> scan_write_issues(const DriveWriteLayout& layout)
{
    std::vector<WriteIssue> out;
    std::error_code ec;
    if (!std::filesystem::exists(layout.journal_pending, ec) || ec)
        return out;
    for (std::filesystem::directory_iterator it(layout.journal_pending, ec), end;
         !ec && it != end; it.increment(ec)) {
        if (it->path().extension() != ".json" || !it->is_regular_file(ec))
            continue;
        std::ifstream in(it->path(), std::ios::binary);
        if (!in)
            continue;
        JournalRecord record;
        try {
            const nlohmann::json j = nlohmann::json::parse(in, nullptr, false);
            std::string err;
            if (!record_from_json(j, record, err))
                continue;
            std::error_code sec;
            const auto bytes = std::filesystem::file_size(
                layout.cache_write / (record.operation_id + ".stage"), sec);
            if (!sec && bytes < record.size && record.error.empty())
                record.error = "stage is shorter than its journal";
        } catch (const std::exception&) {
            continue;
        }
        if (record.state != WriteState::Conflict && record.state != WriteState::Failed
            && record.state != WriteState::Blocked && record.state != WriteState::Uploading
            && record.state != WriteState::CommitUnknown && record.state != WriteState::Dirty
            && record.state != WriteState::Staged)
            continue;
        WriteIssue issue;
        issue.state = record.state;
        issue.operation_id = record.operation_id;
        issue.uri = record.uri;
        issue.drive_path = record.drive_path;
        issue.error = record.error;
        out.push_back(std::move(issue));
    }
    return out;
}

std::optional<WriteStage> WriteStage::reopen(const DriveWriteLayout& layout,
                                             const std::filesystem::path& journal_path,
                                             std::string& err)
{
    std::ifstream in(journal_path, std::ios::binary);
    if (!in) {
        err = "journal open failed";
        return std::nullopt;
    }
    JournalRecord record;
    try {
        const nlohmann::json j = nlohmann::json::parse(in, nullptr, false);
        in.close(); // allow atomic replacement of this journal on Windows
        if (!record_from_json(j, record, err))
            return std::nullopt;
    } catch (const std::exception& ex) {
        err = ex.what();
        return std::nullopt;
    }
    if (journal_path.stem().string() != record.operation_id) {
        err = "journal name";
        return std::nullopt;
    }

    // Authoritative stage path is always under cache_write / op_id.stage.
    record.stage_path = layout.cache_write / (record.operation_id + ".stage");
    if (!path_under(layout.cache_write, record.stage_path)) {
        err = "stage path escapes cache_write";
        return std::nullopt;
    }
    std::error_code ec;
    if (!std::filesystem::is_regular_file(record.stage_path, ec) || ec) {
        err = "stage file missing";
        return std::nullopt;
    }
    const auto actual = std::filesystem::file_size(record.stage_path, ec);
    if (!ec && actual != record.size) {
        // Prefer on-disk size after crash mid-write.
        record.size = actual;
    }

    WriteStage out;
    out.record_ = std::move(record);
    // Handle ids are process-local. Only an uncommitted stage can change owners.
    if (out.record_.state == WriteState::Dirty || out.record_.state == WriteState::Staged)
        out.record_.session_id = 0;
    out.journal_path_ = journal_path;
    out.layout_cache_write_ = layout.cache_write;
    // Interrupted upload is unknown — do not auto-retry as Staged.
    if (out.record_.state == WriteState::Uploading) {
        out.record_.state = WriteState::CommitUnknown;
        out.record_.error = "interrupted during commit";
        (void)out.persist_journal_now(err);
        err.clear();
    }
    return out;
}

std::vector<WriteStage> load_recoverable_stages(const DriveWriteLayout& layout)
{
    std::vector<WriteStage> out;
    std::error_code ec;
    if (!std::filesystem::exists(layout.journal_pending, ec) || ec)
        return out;
    for (std::filesystem::directory_iterator it(layout.journal_pending, ec), end;
         !ec && it != end; it.increment(ec)) {
        if (it->path().extension() != ".json" || !it->is_regular_file(ec))
            continue;
        std::string err;
        std::optional<WriteStage> stage;
        try {
            stage = WriteStage::reopen(layout, it->path(), err);
        } catch (const std::exception&) {
            continue;
        }
        if (!stage)
            continue;
        const auto state = stage->state();
        if (state != WriteState::Dirty && state != WriteState::Staged
            && state != WriteState::CommitUnknown)
            continue;
        out.push_back(std::move(*stage));
    }
    return out;
}

} // namespace pm::vfs::drive
