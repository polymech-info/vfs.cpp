#include "pm/vfs/drive/write_stage.hpp"

#include <chrono>
#include <cstdio>
#include <fstream>
#include <random>
#include <sstream>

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

std::optional<WriteStage> WriteStage::create(const DriveWriteLayout& layout, JournalRecord seed,
                                             std::string& err)
{
    if (!layout.ensure(err))
        return std::nullopt;
    if (seed.operation_id.empty())
        seed.operation_id = make_op_id();
    seed.stage_path = layout.cache_write / (seed.operation_id + ".stage");
    seed.state = WriteState::Dirty;

    {
        std::ofstream out(seed.stage_path, std::ios::binary | std::ios::trunc);
        if (!out) {
            err = "could not create stage file";
            return std::nullopt;
        }
    }

    WriteStage stage;
    stage.record_ = std::move(seed);
    stage.journal_path_ = layout.journal_pending / (stage.record_.operation_id + ".json");
    if (!stage.persist_journal(err)) {
        std::error_code ec;
        std::filesystem::remove(stage.record_.stage_path, ec);
        return std::nullopt;
    }
    return stage;
}

bool WriteStage::write_at(std::uint64_t offset, const void* data, std::size_t n, std::string& err)
{
    if (!data && n > 0) {
        err = "null write buffer";
        return false;
    }
    if (record_.state == WriteState::Committed || record_.state == WriteState::Blocked) {
        err = "stage is not writable in this state";
        return false;
    }
    std::fstream out(record_.stage_path, std::ios::binary | std::ios::in | std::ios::out);
    if (!out) {
        out.open(record_.stage_path, std::ios::binary | std::ios::out | std::ios::trunc);
        if (!out) {
            err = "open stage failed";
            return false;
        }
    }
    out.seekp(static_cast<std::streamoff>(offset), std::ios::beg);
    if (!out) {
        err = "seek failed";
        return false;
    }
    if (n > 0)
        out.write(static_cast<const char*>(data), static_cast<std::streamsize>(n));
    if (!out) {
        err = "write failed";
        return false;
    }
    const auto end = offset + n;
    if (end > record_.size)
        record_.size = end;
    record_.state = WriteState::Dirty;
    return persist_journal(err);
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
    if (authorization_epoch)
        record_.authorization_epoch = authorization_epoch;
    if (create_only)
        record_.create_only = true;
    if (opened.size_known || opened.mtime_known)
        record_.opened = opened;
    return persist_journal(err);
}

bool WriteStage::set_size(std::uint64_t size, std::string& err)
{
    if (record_.state == WriteState::Committed || record_.state == WriteState::Blocked) {
        err = "stage is not writable in this state";
        return false;
    }
    std::error_code ec;
    std::filesystem::resize_file(record_.stage_path, size, ec);
    if (ec) {
        err = ec.message();
        return false;
    }
    record_.size = size;
    record_.state = WriteState::Dirty;
    return persist_journal(err);
}

bool WriteStage::mark(WriteState next, std::string& err)
{
    record_.state = next;
    return persist_journal(err);
}

bool WriteStage::commit_replace(const std::filesystem::path& dest, std::string& err)
{
    if (record_.state == WriteState::Blocked) {
        err = "stage blocked";
        return false;
    }
    std::error_code ec;
    const bool dest_exists = std::filesystem::exists(dest, ec) && !ec;
    if (!dest_exists && !record_.create_only) {
        const bool observed_existing = record_.opened.mtime_known
            || (record_.opened.size_known && record_.opened.size && *record_.opened.size > 0);
        if (observed_existing) {
            record_.state = WriteState::Conflict;
            record_.error = "destination disappeared";
            (void)persist_journal(err);
            err = record_.error;
            return false;
        }
    }
    if (record_.create_only && dest_exists) {
        record_.state = WriteState::Conflict;
        record_.error = "create_only destination exists";
        (void)persist_journal(err);
        err = record_.error;
        return false;
    }
    if (dest_exists && !record_.create_only) {
        if (record_.opened.size_known) {
            const auto sz = std::filesystem::file_size(dest, ec);
            if (ec || sz != *record_.opened.size) {
                record_.state = WriteState::Conflict;
                record_.error = "destination size changed";
                (void)persist_journal(err);
                err = record_.error;
                return false;
            }
        }
        if (record_.opened.mtime_known && record_.opened.mtime_ms) {
            const auto ft = std::filesystem::last_write_time(dest, ec);
            if (ec) {
                record_.state = WriteState::Conflict;
                record_.error = "destination mtime unreadable";
                (void)persist_journal(err);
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
                (void)persist_journal(err);
                err = record_.error;
                return false;
            }
        }
    }
    record_.state = WriteState::Uploading;
    if (!persist_journal(err))
        return false;

    const auto parent = dest.parent_path();
    if (!parent.empty()) {
        std::filesystem::create_directories(parent, ec);
        if (ec) {
            record_.state = WriteState::Failed;
            record_.error = ec.message();
            (void)persist_journal(err);
            err = record_.error;
            return false;
        }
    }
    std::filesystem::path commit_tmp = dest;
    commit_tmp += ".tanit-commit";
    std::filesystem::copy_file(record_.stage_path, commit_tmp,
                               std::filesystem::copy_options::overwrite_existing, ec);
    if (ec) {
        record_.state = WriteState::Failed;
        record_.error = ec.message();
        (void)persist_journal(err);
        err = record_.error;
        return false;
    }
    std::filesystem::rename(commit_tmp, dest, ec);
    if (ec) {
        std::filesystem::remove(commit_tmp, ec);
        record_.state = WriteState::Failed;
        record_.error = "replace failed";
        (void)persist_journal(err);
        err = record_.error;
        return false;
    }
    record_.state = WriteState::Committed;
    std::filesystem::remove(record_.stage_path, ec);
    std::filesystem::remove(journal_path_, ec);
    err.clear();
    return true;
}

std::vector<WriteIssue> scan_write_issues(const DriveWriteLayout& layout)
{
    std::vector<WriteIssue> out;
    std::error_code ec;
    if (!std::filesystem::exists(layout.journal_pending, ec) || ec)
        return out;
    for (std::filesystem::directory_iterator it(layout.journal_pending, ec), end;
         !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file(ec))
            continue;
        std::ifstream in(it->path(), std::ios::binary);
        if (!in)
            continue;
        std::string line;
        std::getline(in, line);
        auto has = [&](std::string_view key) {
            return line.find(std::string(key)) != std::string::npos;
        };
        WriteState state = WriteState::Dirty;
        if (has("\"conflict\""))
            state = WriteState::Conflict;
        else if (has("\"failed\""))
            state = WriteState::Failed;
        else if (has("\"blocked\""))
            state = WriteState::Blocked;
        else if (has("\"uploading\""))
            state = WriteState::Uploading;
        else
            continue;
        WriteIssue issue;
        issue.state = state;
        auto extract = [&](std::string_view key) -> std::string {
            const auto k = std::string("\"") + std::string(key) + "\":\"";
            const auto p = line.find(k);
            if (p == std::string::npos)
                return {};
            const auto start = p + k.size();
            const auto endp = line.find('"', start);
            if (endp == std::string::npos)
                return {};
            return line.substr(start, endp - start);
        };
        issue.operation_id = extract("operation_id");
        issue.uri = extract("uri");
        issue.drive_path = extract("drive_path");
        // error is not quoted with escapes in our minimal journal — best-effort.
        out.push_back(std::move(issue));
    }
    return out;
}

bool WriteStage::persist_journal(std::string& err) const
{
    // Minimal durable line — JSON without pulling nlohmann into this TU's public API.
    std::ofstream out(journal_path_, std::ios::binary | std::ios::trunc);
    if (!out) {
        err = "journal write failed";
        return false;
    }
    out << "{"
        << "\"operation_id\":\"" << record_.operation_id << "\","
        << "\"uri\":\"" << record_.uri << "\","
        << "\"drive_path\":\"" << record_.drive_path << "\","
        << "\"state\":\"" << write_state_name(record_.state) << "\","
        << "\"size\":" << record_.size << ","
        << "\"stage\":\"" << record_.stage_path.generic_string() << "\"";
    if (record_.opened.size_known && record_.opened.size)
        out << ",\"opened_size\":" << *record_.opened.size;
    if (record_.opened.mtime_known && record_.opened.mtime_ms)
        out << ",\"opened_mtime_ms\":" << *record_.opened.mtime_ms;
    out << "}\n";
    if (!out) {
        err = "journal flush failed";
        return false;
    }
    return true;
}

} // namespace pm::vfs::drive
