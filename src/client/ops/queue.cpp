#include <pm/vfs/ops/queue.hpp>

#include "core/path_action.hpp"
#include "fs/journal.hpp"
#include "fs/path_sanitizer.hpp"
#include "fs/mask.hpp"
#include "settings/settings_store.hpp"
#include <pm/vfs/archive/archive.hpp>
#include <pm/vfs/ops/copy.hpp>
#include <pm/vfs/register_builtins.hpp>
#include <pm/vfs/uri.hpp>

#include "logging/logger.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <nlohmann/json.hpp>
#include "string/string_utils.hpp"

namespace pm::vfs::ops {
namespace {

namespace fs = std::filesystem;

bool tasks_enabled()
{
    const char* flag = std::getenv("TANIT_VFS_PERSIST");
    return !(flag != nullptr && flag[0] == '0' && flag[1] == '\0');
}

const char* op_name(Op op)
{
    switch (op) {
    case Op::Copy: return "copy";
    case Op::Move: return "move";
    case Op::Delete: return "delete";
    case Op::Mkdir: return "mkdir";
    case Op::Touch: return "touch";
    case Op::Compress: return "compress";
    }
    return "copy";
}

bool parse_op(const std::string& text, Op& op)
{
    if (text == "copy") { op = Op::Copy; return true; }
    if (text == "move") { op = Op::Move; return true; }
    if (text == "delete") { op = Op::Delete; return true; }
    if (text == "mkdir") { op = Op::Mkdir; return true; }
    if (text == "touch") { op = Op::Touch; return true; }
    if (text == "compress") { op = Op::Compress; return true; }
    return false;
}

const char* strategy_name(ConflictStrategy strategy)
{
    switch (strategy) {
    case ConflictStrategy::Error: return "error";
    case ConflictStrategy::Overwrite: return "overwrite";
    case ConflictStrategy::Skip: return "skip";
    case ConflictStrategy::Rename: return "rename";
    case ConflictStrategy::IfNewer: return "if-newer";
    case ConflictStrategy::Append: return "append";
    case ConflictStrategy::Reget: return "reget";
    }
    return "error";
}

bool parse_strategy(const std::string& text, ConflictStrategy& strategy)
{
    if (text == "error") { strategy = ConflictStrategy::Error; return true; }
    if (text == "overwrite") { strategy = ConflictStrategy::Overwrite; return true; }
    if (text == "skip") { strategy = ConflictStrategy::Skip; return true; }
    if (text == "rename") { strategy = ConflictStrategy::Rename; return true; }
    if (text == "if-newer") { strategy = ConflictStrategy::IfNewer; return true; }
    if (text == "append") { strategy = ConflictStrategy::Append; return true; }
    if (text == "reget") { strategy = ConflictStrategy::Reget; return true; }
    return false;
}

const char* mask_name(pm::filters::MaskKind mask)
{
    switch (mask) {
    case pm::filters::MaskKind::None: return "none";
    case pm::filters::MaskKind::Gitignore: return "gitignore";
    case pm::filters::MaskKind::Ignore: return "ignore";
    }
    return "gitignore";
}

pm::filters::MaskKind parse_mask(const std::string& text)
{
    if (text == "none")
        return pm::filters::MaskKind::None;
    if (text == "ignore")
        return pm::filters::MaskKind::Ignore;
    return pm::filters::MaskKind::Gitignore;
}

fs::path task_dir(bool sync_task)
{
    return media::settings::get_config_dir() / "vfs" / (sync_task ? "sync" : "op");
}

fs::path task_folder(const Job& job)
{
    return task_dir(job.sync_task) / std::to_string(job.id);
}

fs::path task_file(const Job& job)
{
    return task_folder(job) / "config.json";
}

fs::path task_legacy(const Job& job)
{
    return task_dir(job.sync_task) / (std::to_string(job.id) + ".json");
}

void task_write(const Job& job)
{
    if (!job.persist || !tasks_enabled() || job.id == 0)
        return;
    try {
        nlohmann::json body;
        body["version"] = 1;
        body["id"] = job.id;
        body["batch"] = job.batch;
        body["op"] = op_name(job.op);
        body["sync"] = job.sync_task;
        body["mode"] = job.mode == ConflictMode::Manual ? "manual" : "auto";
        body["strategy"] = strategy_name(job.strategy);
        body["intoDest"] = job.into_dest;
        body["permanent"] = job.permanent;
        body["user"] = job.user;
        body["src"] = job.src;
        body["dest"] = job.dest;
        body["error"] = job.error;
        body["skipIssueMask"] = job.skip_issue_mask;
        body["filter"] = {
            {"include", job.filter.include},
            {"exclude", job.filter.exclude},
            {"mask", mask_name(job.filter.mask)},
            {"maskInverse", job.filter.mask_inverse},
            {"npmignore", job.filter.use_npmignore},
            {"dockerignore", job.filter.use_dockerignore},
            {"dotignore", job.filter.use_dotignore},
            {"skipVcs", job.filter.skip_vcs},
        };
        nlohmann::json rules = nlohmann::json::array();
        for (const auto& rule : job.filter.rules) {
            rules.push_back({
                {"enabled", rule.enabled},
                {"include", rule.include},
                {"pattern", rule.pattern},
            });
        }
        body["filter"]["rules"] = std::move(rules);
        body["policy"] = {
            {"skipErrors", job.policy.skip_errors},
            {"verifyDest", job.policy.verify_dest},
            {"waitForOthers", job.policy.wait_for_others},
        };
        body["progress"] = {
            {"filesDone", job.progress.files_done},
            {"filesSkipped", job.progress.files_skipped},
            {"filesTotal", job.progress.files_total},
            {"bytes", job.progress.bytes},
        };
        const std::string text = body.dump(2);
        const fs::path path = task_file(job);
        std::error_code ec;
        fs::create_directories(path.parent_path(), ec);
        const fs::path tmp = path.string() + ".tmp";
        {
            std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
            if (!out)
                return;
            out << text;
            out.flush();
            if (!out)
                return;
        }
        fs::rename(tmp, path, ec);
        if (ec) {
            fs::remove(path, ec);
            fs::rename(tmp, path, ec);
        }
    } catch (...) {
    }
}

struct DoneMark {
    std::string dest;
    bool size_known = false;
    std::uint64_t size = 0;
    bool mtime_known = false;
    std::int64_t mtime = 0;
    bool dest_size_known = false;
    std::uint64_t dest_size = 0;
};

enum class Hold { Keep, Redo, Unavailable };

Hold completion_holds(const std::string& src, const DoneMark& mark)
{
    const auto source = dest_stat(src);
    if (!source)
        return Hold::Unavailable;
    if (source->exists && !source->is_dir && !source->is_link) {
        if (mark.size_known && (!source->size_known || source->size != mark.size))
            return Hold::Redo;
        if (mark.mtime_known && source->mtime != mark.mtime)
            return Hold::Redo;
    }
    if (mark.dest.empty() || !mark.dest_size_known)
        return Hold::Redo;
    const auto dest = dest_stat(mark.dest);
    if (!dest)
        return Hold::Unavailable;
    if (!dest->exists || dest->is_dir || !dest->size_known || dest->size != mark.dest_size)
        return Hold::Redo;
    return Hold::Keep;
}

struct TaskLog {
    media::fs::Journal journal;
    std::vector<std::string> done;
    std::unordered_map<std::string, DoneMark> marks;
    bool damaged = false;
    std::atomic<int> flushing{0};
    std::atomic<bool> retired{false};
};

std::mutex g_journal_mu;
std::unordered_map<std::string, std::shared_ptr<TaskLog>> g_journals;

std::shared_ptr<TaskLog> task_log(const Job& job)
{
    if (!job.persist || !tasks_enabled() || job.id == 0)
        return {};
    const std::string key = task_folder(job).string();
    std::lock_guard lock(g_journal_mu);
    auto& slot = g_journals[key];
    if (slot)
        return slot;
    auto created = std::make_shared<TaskLog>();
    created->journal.open(
        task_folder(job) / "journal.bin",
        job.sync_task ? "sync" : "op",
        1);
    media::fs::JournalState state;
    std::string err;
    if (!created->journal.load(state, err) || state.corrupt) {
        created->damaged = true;
    } else {
        created->done.reserve(state.entries.size());
        for (const auto& row : state.entries) {
            created->done.push_back(row.first);
            DoneMark mark;
            mark.dest = row.second.dest;
            mark.size_known = row.second.src.size_known;
            mark.size = row.second.src.size;
            mark.mtime_known = row.second.src.mtime_known;
            mark.mtime = row.second.src.mtime;
            mark.dest_size_known = row.second.dst.size_known;
            mark.dest_size = row.second.dst.size;
            created->marks.emplace(row.first, std::move(mark));
        }
    }
    slot = std::move(created);
    return slot;
}

bool task_baseline(const Job& job, std::vector<std::string>& done, std::string& err)
{
    const auto log = task_log(job);
    if (!log)
        return true;
    if (log->damaged) {
        err = "The saved task is damaged.";
        return false;
    }
    done = log->done;
    return true;
}

void task_note(const Job& job, const std::string& path, const std::string& dest,
               const SourceIdentity& transferred, std::uint64_t dest_bytes, bool dest_known)
{
    const auto log = task_log(job);
    if (!log || log->damaged || log->retired.load())
        return;
    media::fs::JournalSide src;
    if (transferred.ok && transferred.size_known) {
        src.size_known = true;
        src.size = transferred.size;
    }
    if (transferred.ok && transferred.mtime_known) {
        src.mtime_known = true;
        src.mtime = transferred.mtime;
    }
    media::fs::JournalSide dst;
    if (dest_known) {
        dst.size_known = true;
        dst.size = dest_bytes;
    }
    log->journal.put(path, src, dst, dest);
}

void task_flush_log(const std::shared_ptr<TaskLog>& log, bool durable)
{
    if (!log)
        return;
    log->flushing.fetch_add(1);
    if (log->retired.load()) {
        log->flushing.fetch_sub(1);
        return;
    }
    std::string err;
    log->journal.flush(durable, err);
    if (!durable && !log->retired.load() && log->journal.needs_compact())
        log->journal.compact(err);
    log->flushing.fetch_sub(1);
}

void task_flush_due(bool durable)
{
    std::vector<std::shared_ptr<TaskLog>> logs;
    {
        std::lock_guard lock(g_journal_mu);
        const auto now = std::chrono::steady_clock::now();
        for (const auto& row : g_journals) {
            if (!row.second || row.second->retired.load())
                continue;
            if (durable || row.second->journal.due(now))
                logs.push_back(row.second);
        }
    }
    for (const auto& log : logs)
        task_flush_log(log, durable);
}

void task_flush_job(const Job& job)
{
    task_flush_log(task_log(job), true);
}

void task_retire(const Job& job)
{
    std::shared_ptr<TaskLog> log;
    {
        std::lock_guard lock(g_journal_mu);
        const auto it = g_journals.find(task_folder(job).string());
        if (it == g_journals.end())
            return;
        log = it->second;
        g_journals.erase(it);
    }
    if (!log)
        return;
    log->retired.store(true);
    while (log->flushing.load() > 0)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
}

void task_remove(const Job& job)
{
    if (!job.persist || job.id == 0)
        return;
    try {
        task_retire(job);
        std::error_code ec;
        fs::remove_all(task_folder(job), ec);
        fs::remove(task_legacy(job), ec);
        fs::remove(fs::path(task_legacy(job).string() + ".tmp"), ec);
    } catch (...) {
    }
}

bool source_done(const Job& job, const std::string& src)
{
    return std::find(job.done_src.begin(), job.done_src.end(), src) != job.done_src.end();
}

bool apply_decision(Job& job, Decision decision, std::string& dest_file)
{
    switch (decision) {
    case Decision::OverwriteAll:
        job.strategy = ConflictStrategy::Overwrite;
        return true;
    case Decision::SkipAll:
        job.strategy = ConflictStrategy::Skip;
        return false;
    case Decision::Overwrite:
        return true;
    case Decision::Skip:
        return false;
    case Decision::Rename:
        if (!job.conflict.suggested.empty())
            dest_file = job.conflict.suggested;
        return true;
    case Decision::IfNewer:
        return true;
    case Decision::IfNewerAll:
        job.strategy = ConflictStrategy::IfNewer;
        return true;
    case Decision::Append:
        job.strategy = ConflictStrategy::Append;
        return true;
    case Decision::Reget:
        job.strategy = ConflictStrategy::Reget;
        return true;
    case Decision::Retry:
    case Decision::Cancel:
    case Decision::Error:
        return false;
    }
    return false;
}

[[nodiscard]] CopyWriteMode write_mode_for(ConflictStrategy strategy) noexcept
{
    switch (strategy) {
    case ConflictStrategy::Append:
        return CopyWriteMode::Append;
    case ConflictStrategy::Reget:
        return CopyWriteMode::Reget;
    case ConflictStrategy::Rename:
        return CopyWriteMode::Create;
    case ConflictStrategy::Error:
    case ConflictStrategy::Overwrite:
    case ConflictStrategy::Skip:
    case ConflictStrategy::IfNewer:
        break;
    }
    return CopyWriteMode::Replace;
}

bool should_skip_if_newer(const FileObservation& dest, const Result<FileObservation>& src)
{
    if (!src || dest.mtime == 0 || src->mtime == 0)
        return false;
    // Unix seconds on both sides. Truncating the phone's milliseconds can
    // leave the destination one second behind, which would copy every time.
    return src->mtime <= dest.mtime + 1;
}

void note_node(
    Job& job,
    NodeStatus status,
    const std::string& src,
    const std::string& dst,
    Issue err = Issue::None)
{
    NodeReport row;
    row.status = status;
    row.src = src;
    row.dst = dst;
    row.err = err;
    row.user = job.user;
    job.nodes.push_back(std::move(row));
}

void note_io(
    Job& job,
    IoAction action,
    const std::string& src,
    const std::string& dst,
    Issue err)
{
    if (action == IoAction::Retry)
        return;
    if (action == IoAction::Skip)
        note_node(job, NodeStatus::Skipped, src, dst, err);
    else if (job.state == State::Cancelled)
        note_node(job, NodeStatus::Cancelled, src, dst, err);
    else
        note_node(job, NodeStatus::Failed, src, dst, err);
}

} // namespace

IoAction Queue::ask_io(
    Job& job,
    std::uint64_t id,
    Issue issue,
    const std::string& src,
    const std::string& dest,
    const std::string& detail)
{
    {
        std::lock_guard lock(m_mu);
        auto it = m_jobs.find(id);
        if (it != m_jobs.end())
            job.skip_issue_mask = it->second.skip_issue_mask;
    }
    if ((job.skip_issue_mask & issue_bit(issue)) != 0) {
        job.progress.files_skipped++;
        return IoAction::Skip;
    }
    if (job.mode != ConflictMode::Manual) {
        if (job.strategy == ConflictStrategy::Skip) {
            job.progress.files_skipped++;
            return IoAction::Skip;
        }
        job.state = State::Failed;
        job.error = detail.empty() ? "Copy failed." : detail;
        return IoAction::Stop;
    }
    Conflict conflict;
    conflict.issue = issue;
    conflict.source = src;
    conflict.destination = dest;
    conflict.detail = detail;
    const Decision chosen = wait_decision(id, std::move(conflict));
    {
        std::lock_guard lock(m_mu);
        auto it = m_jobs.find(id);
        if (it != m_jobs.end())
            job.skip_issue_mask = it->second.skip_issue_mask;
    }
    if (chosen == Decision::SkipAll) {
        job.skip_issue_mask |= issue_bit(issue);
        {
            std::lock_guard lock(m_mu);
            auto it = m_jobs.find(id);
            if (it != m_jobs.end())
                it->second.skip_issue_mask = job.skip_issue_mask;
            spread_batch(job);
        }
        job.progress.files_skipped++;
        return IoAction::Skip;
    }
    if (chosen == Decision::Skip) {
        job.progress.files_skipped++;
        return IoAction::Skip;
    }
    if (chosen == Decision::Retry)
        return IoAction::Retry;
    if (chosen == Decision::Cancel) {
        job.state = State::Cancelled;
        return IoAction::Stop;
    }
    job.state = State::Failed;
    job.error = detail.empty() ? "Copy failed." : detail;
    return IoAction::Stop;
}

bool Queue::remove_source(
    Job& job,
    std::uint64_t id,
    const std::string& src,
    const std::string& dest,
    bool leftover_ok,
    const SourceIdentity& expected)
{
    for (;;) {
        if (!checkpoint(job, id)) {
            if (job.error.empty())
                job.error = "The copy finished. The source was kept.";
            return false;
        }
        if (expected.ok && !same_source(expected, source_identity(src))) {
            job.state = State::Failed;
            job.error = "The source changed during the copy. Both files were kept.";
            note_node(job, NodeStatus::Failed, src, dest, Issue::Failed);
            return false;
        }
        const auto gone = remove_uri(src);
        if (gone)
            return true;
        if (gone.error().code == Issue::NotFound)
            return true;
        const bool not_empty = gone.error().message.find("not empty") != std::string::npos
            || gone.error().message.find("Not empty") != std::string::npos;
        if (leftover_ok && not_empty)
            return true;
        const std::string detail = gone.error().message.empty()
            ? "Could not remove the source."
            : gone.error().message;
        const Issue issue = issue_code(gone.error());
        if (!is_skippable(issue)) {
            job.state = State::Failed;
            job.error = detail;
            note_node(job, NodeStatus::Failed, src, dest, issue);
            return false;
        }
        const IoAction action = ask_io(job, id, issue, src, dest, detail);
        note_io(job, action, src, dest, issue);
        if (action == IoAction::Skip) {
            if (!leftover_ok) {
                job.state = State::Failed;
                job.error = "The copy finished. The source was kept.";
                note_node(job, NodeStatus::Failed, src, dest, issue);
                return false;
            }
            return true;
        }
        if (action == IoAction::Stop)
            return false;
    }
}

Queue::Queue()
{
    load_saved();
}

Queue& Queue::instance()
{
    static Queue queue;
    return queue;
}

void Queue::load_saved()
{
    if (!tasks_enabled())
        return;
    const bool buckets[] = {true, false};
    for (const bool sync_task : buckets) {
        std::error_code ec;
        const fs::path dir = task_dir(sync_task);
        if (!fs::is_directory(dir, ec))
            continue;
        for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
            const bool folder = it->is_directory(ec);
            if (!folder && !it->is_regular_file(ec))
                continue;
            const fs::path path = folder ? it->path() / "config.json" : it->path();
            if (!folder && path.extension() != ".json")
                continue;
            if (folder && !fs::is_regular_file(path, ec))
                continue;
            try {
                std::ifstream in(path, std::ios::binary);
                const nlohmann::json body = nlohmann::json::parse(in, nullptr, false);
                if (body.is_discarded() || !body.is_object() || body.value("version", 0) != 1)
                    continue;
                Job job;
                job.id = body.value("id", 0ull);
                job.batch = body.value("batch", job.id);
                if (job.id == 0 || m_jobs.count(job.id) != 0)
                    continue;
                const std::string op = body.value("op", "");
                if (!parse_op(op, job.op))
                    continue;
                job.sync_task = sync_task;
                job.persist = true;
                job.mode = body.value("mode", "auto") == "manual"
                    ? ConflictMode::Manual
                    : ConflictMode::Auto;
                const std::string strategy = body.value("strategy", "error");
                if (!parse_strategy(strategy, job.strategy))
                    job.strategy = ConflictStrategy::Error;
                job.into_dest = body.value("intoDest", false);
                job.permanent = body.value("permanent", true);
                job.user = body.value("user", "");
                job.dest = body.value("dest", "");
                job.error = body.value("error", "");
                job.skip_issue_mask = body.value("skipIssueMask", 0u);
                if (body.contains("src") && body["src"].is_array()) {
                    for (const auto& item : body["src"]) {
                        if (item.is_string())
                            job.src.push_back(item.get<std::string>());
                    }
                }
                if (body.contains("doneSrc") && body["doneSrc"].is_array()) {
                    for (const auto& item : body["doneSrc"]) {
                        if (item.is_string())
                            job.done_src.push_back(item.get<std::string>());
                    }
                }
                if (body.contains("filter") && body["filter"].is_object()) {
                    const auto& filter = body["filter"];
                    if (filter.contains("include") && filter["include"].is_array()) {
                        for (const auto& item : filter["include"]) {
                            if (item.is_string())
                                job.filter.include.push_back(item.get<std::string>());
                        }
                    }
                    if (filter.contains("exclude") && filter["exclude"].is_array()) {
                        for (const auto& item : filter["exclude"]) {
                            if (item.is_string())
                                job.filter.exclude.push_back(item.get<std::string>());
                        }
                    }
                    if (filter.contains("mask") && filter["mask"].is_string())
                        job.filter.mask = parse_mask(filter["mask"].get<std::string>());
                    job.filter.mask_inverse = filter.value("maskInverse", false);
                    job.filter.use_npmignore = filter.value("npmignore", false);
                    job.filter.use_dockerignore = filter.value("dockerignore", false);
                    job.filter.use_dotignore = filter.value("dotignore", false);
                    job.filter.skip_vcs = filter.value("skipVcs", true);
                    if (filter.contains("rules") && filter["rules"].is_array()) {
                        for (const auto& rule : filter["rules"]) {
                            if (!rule.is_object())
                                continue;
                            FilterSpec::Rule row;
                            row.enabled = rule.value("enabled", true);
                            row.include = rule.value("include", false);
                            row.pattern = rule.value("pattern", "");
                            job.filter.rules.push_back(std::move(row));
                        }
                    }
                }
                if (body.contains("policy") && body["policy"].is_object()) {
                    const auto& policy = body["policy"];
                    job.policy.skip_errors = policy.value("skipErrors", false);
                    job.policy.verify_dest = policy.value("verifyDest", false);
                    job.policy.wait_for_others = policy.value("waitForOthers", false);
                }
                if (body.contains("progress") && body["progress"].is_object()) {
                    const auto& progress = body["progress"];
                    job.progress.files_done = progress.value("filesDone", 0ull);
                    job.progress.files_skipped = progress.value("filesSkipped", 0ull);
                    job.progress.files_total = progress.value("filesTotal", 0ull);
                    job.progress.bytes = progress.value("bytes", 0ull);
                }
                if (job.src.empty() && job.op != Op::Compress)
                    continue;
                bool damaged = false;
                std::string damage;
                if (folder) {
                    std::vector<std::string> baseline;
                    if (!task_baseline(job, baseline, damage)) {
                        damaged = true;
                    } else {
                        job.done_src = std::move(baseline);
                        job.progress.files_done = 0;
                    }
                }
                if (damaged) {
                    job.state = State::Failed;
                    job.error = damage;
                    job.pause_requested = false;
                } else {
                    job.state = State::Paused;
                    job.pause_requested = true;
                }
                if (job.id >= m_next)
                    m_next = job.id + 1;
                m_jobs.emplace(job.id, std::move(job));
            } catch (...) {
            }
        }
    }
}

Queue::~Queue()
{
    {
        std::lock_guard lock(m_mu);
        m_listener = {};
        for (auto& row : m_jobs) {
            if (!row.second.persist || !is_active(row.second.state))
                continue;
            Job paused = row.second;
            paused.state = State::Paused;
            paused.pause_requested = true;
            task_write(paused);
        }
        m_shutdown = true;
        m_stop = true;
        m_pending.clear();
        for (auto& wait : m_decision_waits) {
            wait.second.have = true;
            wait.second.decision = Decision::Cancel;
        }
        for (auto& row : m_jobs) {
            if (is_active(row.second.state))
                row.second.state = State::Cancelled;
        }
    }
    m_cv.notify_all();
    if (m_worker.joinable())
        m_worker.join();
    {
        std::unique_lock lock(m_mu);
        m_cv.wait(lock, [&]() { return m_running.empty(); });
    }
    task_flush_due(true);
}

void Queue::spread_batch(const Job& job)
{
    if (job.batch == 0)
        return;
    for (auto& row : m_jobs) {
        if (row.second.batch != job.batch)
            continue;
        row.second.strategy = job.strategy;
        row.second.skip_issue_mask = job.skip_issue_mask;
    }
}

std::uint64_t Queue::enqueue(
    std::vector<std::string> src,
    std::string dest,
    EnqueueOptions options)
{
    ensure_transfer_backends();
    std::uint64_t first = 0;
    {
        std::lock_guard lock(m_mu);
        const std::uint64_t batch = m_next;
        auto push = [&](Job job) {
            job.id = m_next++;
            job.batch = batch;
            job.op = options.op;
            job.mode = options.mode;
            job.strategy = options.strategy;
            job.filter = options.filter;
            job.policy = options.policy;
            job.user = options.user;
            job.permanent = options.permanent;
            job.into_dest = options.into_dest;
            job.persist = options.persist && tasks_enabled();
            job.sync_task = options.sync_task;
            if (options.policy.skip_errors) {
                const Issue skipped[] = {
                    Issue::AccessDenied,
                    Issue::NotFound,
                    Issue::NoSpace,
                    Issue::Failed,
                    Issue::Busy,
                    Issue::PathTooLong,
                    Issue::PathInvalid,
                };
                for (Issue issue : skipped)
                    job.skip_issue_mask |= issue_bit(issue);
            }
            job.state = State::Queued;
            if (job.progress.files_total == 0)
                job.progress.files_total = job.src.empty() ? 1 : job.src.size();
            if (job.progress.file_name.empty()) {
                job.progress.file_name = options.op == Op::Compress
                    ? leaf_name(job.dest)
                    : leaf_name(job.src.empty() ? std::string() : job.src.front());
            }
            if (job.progress.file_name.empty() && !job.src.empty())
                job.progress.file_name = job.src.front();
            const std::uint64_t id = job.id;
            m_jobs[id] = std::move(job);
            if (!m_shutdown)
                task_write(m_jobs[id]);
            m_pending.push_back(id);
            if (first == 0)
                first = id;
            emit_unlocked(m_jobs[id]);
        };

        if (options.op == Op::Compress) {
            Job job;
            job.dest = std::move(dest);
            for (auto& path : src) {
                if (!path.empty())
                    job.src.push_back(std::move(path));
            }
            if (!job.src.empty())
                push(std::move(job));
        } else {
            for (auto& path : src) {
                if (path.empty())
                    continue;
                Job job;
                job.dest = dest;
                job.src = {std::move(path)};
                job.progress.files_total = 1;
                push(std::move(job));
            }
        }
        if (first != 0)
            ensure_worker();
    }
    if (first != 0)
        m_cv.notify_all();
    return first;
}

void Queue::cancel(std::uint64_t id)
{
    resolve(id, Decision::Cancel);
    std::lock_guard lock(m_mu);
    auto it = m_jobs.find(id);
    if (it == m_jobs.end())
        return;
    if (is_terminal(it->second.state))
        return;
    m_pending.erase(
        std::remove(m_pending.begin(), m_pending.end(), id),
        m_pending.end());
    it->second.pause_requested = false;
    it->second.state = State::Cancelled;
    if (!m_shutdown)
        task_remove(it->second);
    emit_unlocked(it->second);
    m_cv.notify_all();
}

void Queue::cancel_all()
{
    std::vector<std::uint64_t> ids;
    {
        std::lock_guard lock(m_mu);
        ids.reserve(m_jobs.size());
        for (const auto& row : m_jobs) {
            if (is_active(row.second.state))
                ids.push_back(row.first);
        }
    }
    for (const auto id : ids)
        cancel(id);
}

bool Queue::pause(std::uint64_t id)
{
    std::lock_guard lock(m_mu);
    auto it = m_jobs.find(id);
    if (it == m_jobs.end() || is_terminal(it->second.state))
        return false;
    it->second.pause_requested = true;
    if (it->second.state == State::PausedForConflict) {
        m_cv.notify_all();
        return true;
    }
    if (it->second.state == State::Queued) {
        m_pending.erase(
            std::remove(m_pending.begin(), m_pending.end(), id),
            m_pending.end());
    }
    it->second.state = State::Paused;
    if (!m_shutdown) {
        task_write(it->second);
        task_flush_job(it->second);
    }
    emit_unlocked(it->second);
    m_cv.notify_all();
    return true;
}

bool Queue::resume(std::uint64_t id)
{
    std::lock_guard lock(m_mu);
    auto it = m_jobs.find(id);
    if (it == m_jobs.end() || is_terminal(it->second.state))
        return false;
    it->second.pause_requested = false;
    if (it->second.state != State::Paused) {
        m_cv.notify_all();
        return true;
    }
    if (m_running.count(id) != 0) {
        it->second.state = State::Running;
    } else {
        it->second.state = State::Queued;
        if (std::find(m_pending.begin(), m_pending.end(), id) == m_pending.end())
            m_pending.push_back(id);
        ensure_worker();
    }
    if (!m_shutdown)
        task_write(it->second);
    emit_unlocked(it->second);
    m_cv.notify_all();
    return true;
}

void Queue::pause_all()
{
    std::vector<std::uint64_t> ids;
    {
        std::lock_guard lock(m_mu);
        for (const auto& row : m_jobs) {
            if (is_active(row.second.state))
                ids.push_back(row.first);
        }
    }
    for (const auto id : ids)
        pause(id);
}

void Queue::resume_all()
{
    std::vector<std::uint64_t> ids;
    {
        std::lock_guard lock(m_mu);
        for (const auto& row : m_jobs) {
            if (row.second.state == State::Paused || row.second.pause_requested)
                ids.push_back(row.first);
        }
    }
    for (const auto id : ids)
        resume(id);
}

bool Queue::resolve(std::uint64_t id, Decision decision)
{
    std::lock_guard lock(m_mu);
    auto wait = m_decision_waits.find(id);
    if (wait == m_decision_waits.end())
        return false;
    wait->second.decision = decision;
    wait->second.have = true;
    m_cv.notify_all();
    return true;
}

std::vector<Job> Queue::snapshot() const
{
    std::lock_guard lock(m_mu);
    std::vector<Job> out;
    out.reserve(m_jobs.size());
    for (const auto& row : m_jobs)
        out.push_back(row.second);
    return out;
}

std::vector<Job> Queue::snapshot_batch(std::uint64_t batch) const
{
    std::lock_guard lock(m_mu);
    std::vector<Job> out;
    for (const auto& row : m_jobs) {
        if (row.second.batch == batch)
            out.push_back(row.second);
    }
    return out;
}

bool Queue::wait_batch(std::uint64_t batch)
{
    if (batch == 0)
        return false;
    std::unique_lock lock(m_mu);
    m_cv.wait(lock, [&]() {
        bool any = false;
        for (const auto& row : m_jobs) {
            if (row.second.batch != batch)
                continue;
            any = true;
            const auto s = row.second.state;
            if (is_active(s))
                return false;
        }
        return any || m_stop;
    });
    if (m_stop)
        return false;
    bool ok = true;
    bool any = false;
    for (const auto& row : m_jobs) {
        if (row.second.batch != batch)
            continue;
        any = true;
        if (row.second.state != State::Done)
            ok = false;
    }
    return any && ok;
}

void Queue::set_listener(Listener listener)
{
    std::lock_guard lock(m_mu);
    m_listener = std::move(listener);
}

void Queue::report(const Progress& progress)
{
    std::lock_guard lock(m_mu);
    Job job;
    job.id = 1;
    job.state = State::Running;
    job.progress = progress;
    emit_progress_unlocked(job, false);
}

std::atomic<bool>& Queue::external_cancel()
{
    static std::atomic<bool> flag{false};
    return flag;
}

void Queue::emit_unlocked(const Job& job)
{
    const Listener listener = m_listener;
    if (!listener)
        return;
    const Job copy = job;
    m_mu.unlock();
    try {
        listener(copy);
    } catch (...) {
        m_mu.lock();
        throw;
    }
    m_mu.lock();
}

void Queue::emit_progress_unlocked(const Job& job, bool force)
{
    if (!force && job.state == State::Running) {
        int pct = -1;
        if (job.progress.files_total > 0) {
            const auto finished =
                job.progress.files_done + job.progress.files_skipped;
            double frac = static_cast<double>(finished)
                / static_cast<double>(job.progress.files_total);
            if (job.progress.file_bytes_total > 0
                && finished < job.progress.files_total) {
                frac += (static_cast<double>(job.progress.file_bytes)
                        / static_cast<double>(job.progress.file_bytes_total))
                    / static_cast<double>(job.progress.files_total);
            }
            pct = static_cast<int>(frac * 100.0);
            if (pct > 100)
                pct = 100;
        } else if (job.progress.file_bytes_total > 0) {
            pct = static_cast<int>(
                (job.progress.file_bytes * 100)
                / job.progress.file_bytes_total);
        }
        auto& gate = m_progress_gate[job.id];
        const auto now = std::chrono::steady_clock::now();
        constexpr auto k_min_gap = std::chrono::milliseconds(100);
        if (gate.last.time_since_epoch().count() != 0 && now - gate.last < k_min_gap)
            return;
        gate.last_pct = pct;
        gate.last_bytes = job.progress.file_bytes;
        gate.last = now;
    } else {
        m_progress_gate.erase(job.id);
    }
    emit_unlocked(job);
}

void Queue::ensure_worker()
{
    if (m_worker_started)
        return;
    m_worker_started = true;
    m_worker = std::thread([this]() { worker_loop(); });
}

void Queue::spawn_job(std::uint64_t id)
{
    // Caller already inserted `id` into `m_running` under `m_mu`.
    std::thread([this, id]() {
        try {
            run_job(id);
        } catch (const std::exception& ex) {
            std::lock_guard lock(m_mu);
            auto it = m_jobs.find(id);
            if (it != m_jobs.end()
                && it->second.state != State::Done
                && it->second.state != State::Cancelled) {
                it->second.state = State::Failed;
                it->second.error = ex.what();
            }
        } catch (...) {
            std::lock_guard lock(m_mu);
            auto it = m_jobs.find(id);
            if (it != m_jobs.end()
                && it->second.state != State::Done
                && it->second.state != State::Cancelled) {
                it->second.state = State::Failed;
                it->second.error = "Copy failed.";
            }
        }
        {
            std::lock_guard lock(m_mu);
            m_running.erase(id);
            m_progress_gate.erase(id);
            m_decision_waits.erase(id);
        }
        m_cv.notify_all();
    }).detach();
}

void Queue::worker_loop()
{
    for (;;) {
        std::uint64_t id = 0;
        {
            std::unique_lock lock(m_mu);
            m_cv.wait_for(lock, std::chrono::milliseconds(200), [&]() {
                return m_stop || !m_pending.empty();
            });
            if (m_pending.empty()) {
                const bool stop = m_stop;
                lock.unlock();
                task_flush_due(stop);
                if (stop)
                    return;
                continue;
            }
            const auto can_start = [&](std::uint64_t candidate) {
                if (m_running.size() >= 4)
                    return false;
                const auto chosen = m_jobs.find(candidate);
                if (chosen == m_jobs.end())
                    return true;
                const Op op = chosen->second.op;
                const std::uint64_t batch = chosen->second.batch;
                if (batch != 0
                    && (op == Op::Copy || op == Op::Move || op == Op::Delete)) {
                    for (std::uint64_t rid : m_running) {
                        if (rid == candidate)
                            continue;
                        const auto other = m_jobs.find(rid);
                        if (other != m_jobs.end() && other->second.batch == batch)
                            return false;
                    }
                }
                if (!chosen->second.policy.wait_for_others)
                    return true;
                for (const auto& row : m_jobs) {
                    if (row.first == candidate)
                        continue;
                    const Op rowOp = row.second.op;
                    if (rowOp != Op::Copy && rowOp != Op::Move && rowOp != Op::Delete)
                        continue;
                    const State state = row.second.state;
                    if (state == State::Running || state == State::Paused
                        || state == State::PausedForConflict
                        || m_running.count(row.first) != 0)
                        return false;
                }
                for (std::uint64_t pending_id : m_pending) {
                    if (pending_id == candidate)
                        continue;
                    const auto pending = m_jobs.find(pending_id);
                    if (pending == m_jobs.end() || pending->second.policy.wait_for_others)
                        continue;
                    const Op rowOp = pending->second.op;
                    if (rowOp == Op::Copy || rowOp == Op::Move || rowOp == Op::Delete)
                        return false;
                }
                return true;
            };
            const auto any_runnable = [&] {
                for (std::uint64_t candidate : m_pending) {
                    if (can_start(candidate))
                        return true;
                }
                return false;
            };
            auto flush_at = std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
            while (!any_runnable()) {
                if (m_pending.empty())
                    break;
                const auto now = std::chrono::steady_clock::now();
                if (now >= flush_at) {
                    lock.unlock();
                    task_flush_due(false);
                    lock.lock();
                    flush_at = std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
                    continue;
                }
                m_cv.wait_until(lock, flush_at, [&] { return any_runnable(); });
            }
            if (m_pending.empty())
                continue;
            auto picked = m_pending.end();
            for (auto it = m_pending.begin(); it != m_pending.end(); ++it) {
                if (can_start(*it)) {
                    picked = it;
                    break;
                }
            }
            if (picked == m_pending.end())
                continue;
            id = *picked;
            m_pending.erase(picked);
            // Reserve before releasing the lock so shutdown cannot race spawn.
            m_running.insert(id);
        }
        // Unlimited concurrency across batches; same-batch transfers stay serial.
        spawn_job(id);
    }
}

Decision Queue::wait_decision(std::uint64_t id, Conflict conflict)
{
    std::unique_lock lock(m_mu);
    auto it = m_jobs.find(id);
    if (it == m_jobs.end() || m_stop || it->second.state == State::Cancelled)
        return Decision::Cancel;
    it->second.state = State::PausedForConflict;
    it->second.conflict = std::move(conflict);
    m_decision_waits[id] = {};
    emit_unlocked(it->second);
    m_cv.wait(lock, [&]() {
        if (m_stop)
            return true;
        it = m_jobs.find(id);
        if (it == m_jobs.end() || it->second.state == State::Cancelled)
            return true;
        const auto wait = m_decision_waits.find(id);
        return wait != m_decision_waits.end() && wait->second.have;
    });
    Decision decision = Decision::Cancel;
    const auto wait = m_decision_waits.find(id);
    if (wait != m_decision_waits.end() && wait->second.have)
        decision = wait->second.decision;
    m_decision_waits.erase(id);
    it = m_jobs.find(id);
    if (it != m_jobs.end() && it->second.state == State::Cancelled)
        decision = Decision::Cancel;
    if (it != m_jobs.end()) {
        if (it->second.state == State::Cancelled || decision == Decision::Cancel)
            it->second.state = State::Cancelled;
        else if (it->second.state == State::PausedForConflict)
            it->second.state = State::Running;
        it->second.conflict = {};
        emit_unlocked(it->second);
    }
    return decision;
}

bool Queue::hold_if_paused(Job& job, std::uint64_t id)
{
    std::unique_lock lock(m_mu);
    auto it = m_jobs.find(id);
    if (it == m_jobs.end() || it->second.state == State::Cancelled) {
        job.state = State::Cancelled;
        return false;
    }
    if (!it->second.pause_requested)
        return true;
    if (it->second.state != State::PausedForConflict) {
        it->second.state = State::Paused;
        job.state = State::Paused;
        emit_unlocked(it->second);
    }
    m_cv.wait(lock, [&]() {
        if (m_stop)
            return true;
        it = m_jobs.find(id);
        if (it == m_jobs.end() || it->second.state == State::Cancelled)
            return true;
        return !it->second.pause_requested;
    });
    if (m_stop || it == m_jobs.end() || it->second.state == State::Cancelled) {
        job.state = State::Cancelled;
        return false;
    }
    if (it->second.state == State::Paused) {
        it->second.state = State::Running;
        emit_unlocked(it->second);
    }
    job.state = it->second.state;
    job.pause_requested = false;
    return true;
}

void Queue::publish_collect(
    Job& job,
    std::uint64_t id,
    const std::string& path,
    bool count)
{
    job.progress.collecting = true;
    if (count)
        job.progress.files_seen++;
    job.progress.current_path = path;
    job.progress.file_name = leaf_name(path);
    if (job.progress.file_name.empty())
        job.progress.file_name = path;
    std::lock_guard lock(m_mu);
    auto it = m_jobs.find(id);
    if (it == m_jobs.end())
        return;
    it->second.progress = job.progress;
    emit_progress_unlocked(it->second, false);
}

bool Queue::checkpoint(Job& job, std::uint64_t id)
{
    if (!hold_if_paused(job, id))
        return false;
    std::lock_guard lock(m_mu);
    auto it = m_jobs.find(id);
    if (it == m_jobs.end() || it->second.state == State::Cancelled) {
        job.state = State::Cancelled;
        return false;
    }
    job.pause_requested = it->second.pause_requested;
    job.skip_issue_mask = it->second.skip_issue_mask;
    return true;
}

void Queue::run_compress(Job& job, std::uint64_t id)
{
    const Kind kind = classify(job.dest);
    if (kind != Kind::None && kind != Kind::Archive) {
        job.state = State::Failed;
        job.error = "Compress writes a zip in a local folder.";
        return;
    }
    const auto existing = dest_stat(job.dest);
    if (existing && existing->exists) {
        job.state = State::Failed;
        job.error = "Already exists.";
        return;
    }

    namespace fs = std::filesystem;
    fs::path out_path;
    fs::path temp_path;
    const bool nested = kind == Kind::Archive;
    if (!nested) {
        out_path = media::path::path_from_utf8(job.dest);
    } else {
        std::string ending = ".zip";
        std::string lower = leaf_name(job.dest);
        lower = media::strutil::lower_ascii(std::move(lower));
        if (lower.size() >= 7 && lower.compare(lower.size() - 7, 7, ".tar.gz") == 0)
            ending = ".tar.gz";
        else if (lower.size() >= 4 && lower.compare(lower.size() - 4, 4, ".tgz") == 0)
            ending = ".tgz";
        else if (lower.size() >= 4 && lower.compare(lower.size() - 4, 4, ".tar") == 0)
            ending = ".tar";
        const fs::path dir = fs::temp_directory_path() / "tanit-archive";
        std::error_code ec;
        fs::create_directories(dir, ec);
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        temp_path = dir / ("compress-" + std::to_string(stamp) + ending);
        out_path = temp_path;
    }

    std::vector<fs::path> sources;
    sources.reserve(job.src.size());
    for (const auto& path : job.src) {
        if (!path.empty())
            sources.emplace_back(media::path::path_from_utf8(path));
    }

    const auto made = archive::create(out_path, sources, [&](const archive::CreateTick& tick) {
        if (!checkpoint(job, id))
            return false;
        if (tick.files_total == 0)
            return true;
        std::lock_guard lock(m_mu);
        auto it = m_jobs.find(id);
        if (it == m_jobs.end() || it->second.state == State::Cancelled) {
            job.state = State::Cancelled;
            return false;
        }
        job.progress.file_name.assign(tick.name.begin(), tick.name.end());
        job.progress.files_total = tick.files_total == 0 ? 1 : tick.files_total;
        job.progress.files_done = tick.file_index;
        job.progress.file_bytes = tick.file_bytes;
        job.progress.file_bytes_total = tick.file_bytes_total;
        it->second.progress = job.progress;
        emit_progress_unlocked(it->second, false);
        return job.state == State::Running;
    }, [&](const fs::path& path, bool is_dir) {
        archive::WalkChoice choice;
        const pm::vfs::ops::FilterChoice picked = filter_choice(
            media::path::path_to_utf8(path), is_dir, job.filter);
        choice.take = picked.take;
        choice.descend = picked.descend;
        return choice;
    });

    std::error_code ec;
    if (made.cancelled || job.state == State::Cancelled) {
        job.state = State::Cancelled;
        if (!temp_path.empty())
            fs::remove(temp_path, ec);
        return;
    }
    if (!made.ok) {
        job.state = State::Failed;
        job.error = made.err.empty() ? "Compress failed." : made.err;
        if (!temp_path.empty())
            fs::remove(temp_path, ec);
        return;
    }
    if (!nested)
        return;
    if (!checkpoint(job, id)) {
        fs::remove(temp_path, ec);
        job.state = State::Cancelled;
        return;
    }
    const auto added = archive::add_file(job.dest, temp_path);
    fs::remove(temp_path, ec);
    if (job.state == State::Cancelled)
        return;
    if (!added.ok) {
        job.state = State::Failed;
        job.error = added.err.empty() ? "Compress failed." : added.err;
    }
}

void Queue::run_delete(Job& job, std::uint64_t id)
{
    namespace fs = std::filesystem;
    const auto fail = [&](const std::string& path, const std::string& detail) {
        job.state = State::Failed;
        job.error = detail.empty() ? "Could not delete." : detail;
        note_node(job, NodeStatus::Failed, path, path, Issue::Failed);
    };
    const auto note_ok = [&](const std::string& path) {
        job.progress.files_done++;
        if (job.progress.files_done > job.progress.files_total)
            job.progress.files_total = job.progress.files_done;
        note_node(job, NodeStatus::Ok, path, path);
        {
            std::lock_guard lock(m_mu);
            auto it = m_jobs.find(id);
            if (it != m_jobs.end()) {
                it->second.progress = job.progress;
                emit_unlocked(it->second);
            }
        }
    };
    const auto show_delete = [&](const std::string& path) {
        job.progress.collecting = false;
        job.progress.current_path = path;
        job.progress.file_name = leaf_name(path);
        if (job.progress.file_name.empty())
            job.progress.file_name = path;
        std::lock_guard lock(m_mu);
        auto it = m_jobs.find(id);
        if (it == m_jobs.end())
            return;
        it->second.progress = job.progress;
        emit_progress_unlocked(it->second, true);
    };
    /// Skip continues with the next path. Retry asks the caller to repeat.
    const auto recover = [&](
                             const std::string& path,
                             Issue issue,
                             const std::string& detail) -> IoAction {
        const Issue use = issue != Issue::None ? issue : Issue::Failed;
        const std::string text = detail.empty() ? "Could not delete." : detail;
        if (!is_skippable(use)) {
            job.state = State::Failed;
            job.error = text;
            note_node(job, NodeStatus::Failed, path, path, use);
            return IoAction::Stop;
        }
        const IoAction action = ask_io(job, id, use, path, path, text);
        note_io(job, action, path, path, use);
        return action;
    };
    const auto erase = [&](const std::string& path, bool tree) -> bool {
        for (;;) {
            if (!checkpoint(job, id))
                return false;
            show_delete(path);
            if (!job.permanent) {
                if (!pm::vfs::can_recycle(path)) {
                    fail(path,
                         classify(path) != Kind::None
                             ? "Recycle Bin is only for local files. Enable Delete permanently."
                             : "Recycle Bin is only supported on Windows. Enable Delete permanently.");
                    return false;
                }
                if (!tree) {
                    const auto st = dest_stat(path);
                    if (!st || (st->exists && st->is_dir && !st->is_link)) {
                        if (!st || !st->exists)
                            return true;
                        std::error_code empty_ec;
                        const bool empty = fs::is_empty(
                            media::path::path_from_utf8(path), empty_ec);
                        if (empty_ec || !empty)
                            return true;
                    }
                }
#if defined(_WIN32)
                std::string recycle_err;
                if (!media::path_action_recycle_win32(
                        media::path::path_from_utf8(path), recycle_err)) {
                    const IoAction action = recover(
                        path,
                        Issue::Failed,
                        recycle_err.empty() ? "Recycle Bin failed." : recycle_err);
                    if (action == IoAction::Retry)
                        continue;
                    return action == IoAction::Skip;
                }
                note_ok(path);
                return true;
#endif
            }
            std::error_code ec;
            if (tree && classify(path) == Kind::None) {
                const auto wipe = [&](auto&& self, const std::string& child) -> bool {
                    if (!checkpoint(job, id))
                        return false;
                    const auto st = dest_stat(child);
                    if ((st && !st->exists) || (!st && st.error().message.empty()))
                        return true;
                    if (!st) {
                        ec = std::make_error_code(std::errc::io_error);
                        return false;
                    }
                    const fs::path native = media::path::path_from_utf8(child);
                    if (!st->is_dir || st->is_link) {
                        fs::remove(native, ec);
                        return !ec;
                    }
                    std::error_code list_ec;
                    fs::directory_iterator it(native, list_ec);
                    const fs::directory_iterator end;
                    while (!list_ec && it != end) {
                        const std::string next = media::path::path_to_utf8(it->path());
                        it.increment(list_ec);
                        if (!next.empty() && !self(self, next))
                            return false;
                    }
                    if (list_ec) {
                        ec = list_ec;
                        return false;
                    }
                    fs::remove(native, ec);
                    return !ec;
                };
                const bool wiped = wipe(wipe, path);
                if (!wiped && job.state == State::Cancelled)
                    return false;
                if (!wiped && !ec)
                    ec = std::make_error_code(std::errc::io_error);
            } else {
                const auto gone = remove_uri(path, tree);
                if (!gone && gone.error().code != Issue::NotFound) {
                    const IoAction action = recover(
                        path,
                        issue_code(gone.error()),
                        gone.error().message.empty() ? "Could not delete." : gone.error().message);
                    if (action == IoAction::Retry)
                        continue;
                    return action == IoAction::Skip;
                }
                ec.clear();
            }
            if (ec) {
                const IoAction action = recover(path, issue_from_error(ec), ec.message());
                if (action == IoAction::Retry)
                    continue;
                return action == IoAction::Skip;
            }
            note_ok(path);
            return true;
        }
    };

    std::vector<std::string> skipped_roots;
    const auto fold_path = [](std::string path) {
        for (char& c : path) {
            if (c == '\\')
                c = '/';
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        return path;
    };
    const auto held_back = [&](const std::string& path) {
        const std::string key = fold_path(path);
        for (const auto& root : skipped_roots) {
            if (key.size() < root.size())
                continue;
            if (key.compare(0, root.size(), root) != 0)
                continue;
            if (key.size() == root.size() || key[root.size()] == '/')
                return true;
        }
        return false;
    };
    /// List a local tree before anything is removed. Cancel leaves the disk untouched.
    /// Skipped paths are remembered and left in place; the walk itself stores nothing.
    const auto scan = [&](auto&& self, const std::string& path, bool count_self) -> bool {
        if (!checkpoint(job, id))
            return false;
        if (held_back(path))
            return true;
        publish_collect(job, id, path, count_self);
        Result<FileObservation> st;
        for (;;) {
            st = dest_stat(path);
            if (st)
                break;
            const IoAction action = recover(
                path,
                issue_code(st.error()),
                st.error().message.empty() ? "Unable to read the source." : st.error().message);
            if (action == IoAction::Retry)
                continue;
            if (action == IoAction::Skip) {
                skipped_roots.push_back(fold_path(path));
                return true;
            }
            return false;
        }
        // A link is a leaf, even when it is also tagged as a directory.
        if (!st->exists || !st->is_dir || st->is_link)
            return true;
        for (;;) {
            std::error_code ec;
            bool stop = false;
            try {
                fs::directory_iterator it(media::path::path_from_utf8(path), ec);
                const fs::directory_iterator end;
                while (!ec && it != end) {
                    if (!checkpoint(job, id))
                        return false;
                    std::string child = media::path::path_to_utf8(it->path());
                    if (child.empty())
                        child = media::path::path_to_utf8(it->path());
                    it.increment(ec);
                    if (!child.empty() && !self(self, child, true)) {
                        stop = true;
                        break;
                    }
                }
            } catch (const fs::filesystem_error& ex) {
                ec = ex.code();
            }
            if (stop)
                return false;
            if (!ec)
                return true;
            const IoAction action = recover(path, issue_from_error(ec), ec.message());
            if (action == IoAction::Retry)
                continue;
            if (action == IoAction::Skip) {
                skipped_roots.push_back(fold_path(path));
                return true;
            }
            return false;
        }
    };
    /// Second pass after the user skipped some paths. Those subtrees stay on disk.
    const auto erase_kept = [&](auto&& self, const std::string& path) -> bool {
        if (held_back(path))
            return true;
        if (!checkpoint(job, id))
            return false;
        const auto st = dest_stat(path);
        if (!st || !st->exists)
            return true;
        if (!st->is_dir || st->is_link)
            return erase(path, false);
        std::error_code ec;
        try {
            fs::directory_iterator it(media::path::path_from_utf8(path), ec);
            const fs::directory_iterator end;
            while (!ec && it != end) {
                std::string child = media::path::path_to_utf8(it->path());
                if (child.empty())
                    child = media::path::path_to_utf8(it->path());
                it.increment(ec);
                if (!child.empty() && !self(self, child))
                    return false;
            }
        } catch (const fs::filesystem_error& ex) {
            ec = ex.code();
        }
        if (ec)
            return erase(path, false);
        std::error_code empty_ec;
        if (!fs::is_empty(media::path::path_from_utf8(path), empty_ec) || empty_ec)
            return true;
        return erase(path, false);
    };

    const auto walk = [&](auto&& self, const std::string& path) -> bool {
        if (!checkpoint(job, id))
            return false;
        publish_collect(job, id, path, true);
        Result<FileObservation> st;
        for (;;) {
            st = dest_stat(path);
            if (st)
                break;
            const IoAction action = recover(
                path,
                issue_code(st.error()),
                st.error().message.empty() ? "Unable to read the source." : st.error().message);
            if (action == IoAction::Retry)
                continue;
            return action == IoAction::Skip;
        }
        if (!st->exists)
            return true;
        const Kind kind = classify(path);
        if (kind != Kind::None) {
            // Gitignore cannot be read on a remote folder. The selected URI is
            // the object. Include, exclude, and extra ignore files still need
            // a local walk, so those stay refused.
            if (job.filter.use_npmignore
                || job.filter.use_dockerignore
                || job.filter.use_dotignore
                || !job.filter.rules.empty()
                || !job.filter.include.empty()
                || !job.filter.exclude.empty()) {
                fail(path, "Delete masks apply to local folders.");
                return false;
            }
            return erase(path, st->is_dir && !st->is_link);
        }
        const FilterChoice choice = filter_choice(path, st->is_dir && !st->is_link, job.filter);
        const bool plain = job.filter.mask == pm::filters::MaskKind::None
            && job.filter.include.empty()
            && job.filter.exclude.empty();
        const bool whole_tree = job.filter.rules.empty()
            && job.filter.include.empty()
            && job.filter.exclude.empty()
            && !job.filter.use_npmignore
            && !job.filter.use_dockerignore
            && !job.filter.use_dotignore;
        if (!st->is_dir || st->is_link)
            return choice.take ? erase(path, false) : true;
        if (!choice.descend && !choice.take)
            return true;
        if (choice.take && whole_tree && (plain || job.filter.mask_inverse)) {
            skipped_roots.clear();
            if (!scan(scan, path, false))
                return false;
            if (job.state != State::Running)
                return false;
            if (skipped_roots.empty())
                return erase(path, true);
            return erase_kept(erase_kept, path);
        }
        const fs::path folder = media::path::path_from_utf8(path);
        std::error_code ec;
        try {
            fs::directory_iterator it(folder, ec);
            const fs::directory_iterator end;
            while (!ec && it != end) {
                if (!checkpoint(job, id))
                    return false;
                std::string child = media::path::path_to_utf8(it->path());
                if (child.empty())
                    child = media::path::path_to_utf8(it->path());
                it.increment(ec);
                if (!child.empty() && !self(self, child))
                    return false;
            }
        } catch (const fs::filesystem_error& ex) {
            ec = ex.code();
        }
        if (ec) {
            const IoAction action = recover(path, issue_from_error(ec), ec.message());
            if (action == IoAction::Retry)
                return self(self, path);
            if (action != IoAction::Skip)
                return false;
        }
        if (job.filter.mask == pm::filters::MaskKind::None && choice.take) {
            // Empty folder left after filtered walk — same permanence as leaves.
            if (!erase(path, false))
                return false;
        }
        return true;
    };

    for (const auto& src : job.src) {
        if (job.state != State::Running)
            break;
        if (!walk(walk, src))
            break;
    }
}

void Queue::run_job(std::uint64_t id)
{
    Job job;
    {
        std::lock_guard lock(m_mu);
        auto it = m_jobs.find(id);
        if (it == m_jobs.end())
            return;
        if (m_stop || it->second.state == State::Cancelled) {
            it->second.state = State::Cancelled;
            job = it->second;
            emit_unlocked(job);
            return;
        }
        if (it->second.pause_requested)
            it->second.state = State::Paused;
        else
            it->second.state = State::Running;
        if (it->second.op == Op::Copy
            || it->second.op == Op::Move
            || it->second.op == Op::Delete) {
            it->second.progress.collecting = true;
            if (!it->second.src.empty()) {
                it->second.progress.current_path = it->second.src.front();
                const std::string leaf = leaf_name(it->second.progress.current_path);
                if (!leaf.empty())
                    it->second.progress.file_name = leaf;
            }
        }
        job = it->second;
        emit_unlocked(job);
    }
    if (!checkpoint(job, id)) {
        job.state = State::Cancelled;
    }

    if (job.op == Op::Compress) {
        if (job.state == State::Running)
            run_compress(job, id);
    } else if (job.op == Op::Delete) {
        if (job.state == State::Running)
            run_delete(job, id);
    } else for (std::size_t i = 0; job.state == State::Running && i < job.src.size(); ++i) {
        if (!checkpoint(job, id))
            break;

        const std::string& src = job.src[i];
        job.progress.collecting = true;
        job.progress.files_seen = 0;
        job.progress.current_path = src;
        job.progress.file_name = leaf_name(src);
        if (job.progress.file_name.empty())
            job.progress.file_name = src;
        job.progress.file_bytes = 0;
        job.progress.file_bytes_total = 0;
        if ((job.op == Op::Copy || job.op == Op::Move)
            && classify(src) == Kind::None
            && classify(job.dest) == Kind::None) {
            const auto root = dest_stat(src);
            if (root && root->is_dir && !root->is_link) {
                const std::string placed = job.into_dest
                    ? job.dest
                    : join_dest(job.dest, leaf_name(src));
                auto resolved = [](const std::filesystem::path& path) {
                    std::error_code ec;
                    auto canon = std::filesystem::weakly_canonical(path, ec);
                    if (!ec)
                        return canon;
                    auto abs = std::filesystem::absolute(path, ec);
                    if (ec)
                        abs = path;
                    return abs.lexically_normal();
                };
                const auto src_real = resolved(media::path::path_from_utf8(src));
                const auto dest_real = resolved(media::path::path_from_utf8(placed));
                const std::string rel = dest_real.lexically_relative(src_real).generic_string();
                if (!rel.empty() && rel != ".." && rel.rfind("../", 0) != 0) {
                    job.state = State::Failed;
                    job.error = "Cannot copy a folder into itself.";
                    note_node(job, NodeStatus::Failed, src, placed, Issue::PathInvalid);
                    break;
                }
            }
        }
        {
            std::lock_guard lock(m_mu);
            auto it = m_jobs.find(id);
            if (it != m_jobs.end()) {
                it->second.progress = job.progress;
                emit_unlocked(it->second);
            }
        }

        if (job.op == Op::Mkdir || job.op == Op::Touch) {
            const std::string target = src;
            Result<FileObservation> st;
            bool st_ready = false;
            for (;;) {
                st = dest_stat(target);
                if (st) {
                    st_ready = true;
                    break;
                }
                const Issue issue = issue_code(st.error());
                const std::string detail = st.error().message.empty()
                    ? "Could not inspect the destination."
                    : st.error().message;
                if (!is_skippable(issue)) {
                    job.state = State::Failed;
                    job.error = detail;
                    note_node(job, NodeStatus::Failed, target, target, issue);
                    break;
                }
                const IoAction action = ask_io(
                    job, id, issue, target, target, detail);
                note_io(job, action, target, target, issue);
                if (action == IoAction::Skip)
                    break;
                if (action == IoAction::Stop)
                    break;
            }
            if (!st_ready) {
                if (job.state != State::Running)
                    break;
                continue;
            }

            if (job.op == Op::Mkdir) {
                if (st->exists && st->is_dir) {
                    job.progress.files_done++;
                    note_node(job, NodeStatus::Ok, target, target);
                    continue;
                }
                if (st->exists && !st->is_dir) {
                    const IoAction action = ask_io(
                        job,
                        id,
                        Issue::Exists,
                        target,
                        target,
                        "A file already exists at this path.");
                    note_io(job, action, target, target, Issue::Exists);
                    if (action == IoAction::Skip)
                        continue;
                    job.state = State::Failed;
                    job.error = "A file already exists at this path.";
                    break;
                }
                bool made_ok = false;
                for (;;) {
                    const auto made = ensure_dir(target);
                    if (made) {
                        made_ok = true;
                        break;
                    }
                    const Issue issue = issue_code(made.error());
                    const std::string detail = made.error().message.empty()
                        ? "Could not create the folder."
                        : made.error().message;
                    if (!is_skippable(issue)) {
                        job.state = State::Failed;
                        job.error = detail;
                        note_node(job, NodeStatus::Failed, target, target, issue);
                        break;
                    }
                    const IoAction action = ask_io(
                        job, id, issue, target, target, detail);
                    note_io(job, action, target, target, issue);
                    if (action == IoAction::Skip)
                        break;
                    if (action == IoAction::Stop)
                        break;
                }
                if (made_ok) {
                    job.progress.files_done++;
                    note_node(job, NodeStatus::Ok, target, target);
                }
                if (job.state != State::Running)
                    break;
                continue;
            }

            if (st->exists && st->is_dir) {
                job.state = State::Failed;
                job.error = "A folder already exists at this path.";
                note_node(
                    job, NodeStatus::Failed, target, target, Issue::PathInvalid);
                break;
            }
            if (st->exists) {
                bool write = false;
                if (job.mode == ConflictMode::Manual) {
                    const Decision chosen = wait_decision(
                        id,
                        Conflict{
                            Issue::Exists,
                            target,
                            target,
                            {},
                            "File already exists.",
                        });
                    if (chosen == Decision::Cancel || chosen == Decision::Error) {
                        job.state = chosen == Decision::Cancel
                            ? State::Cancelled
                            : State::Failed;
                        if (job.state == State::Failed)
                            job.error = "File already exists.";
                        note_node(
                            job,
                            job.state == State::Cancelled
                                ? NodeStatus::Cancelled
                                : NodeStatus::Failed,
                            target,
                            target,
                            Issue::Exists);
                        break;
                    }
                    if (chosen == Decision::Skip || chosen == Decision::SkipAll) {
                        if (chosen == Decision::SkipAll)
                            job.strategy = ConflictStrategy::Skip;
                        job.progress.files_skipped++;
                        note_node(
                            job, NodeStatus::Skipped, target, target, Issue::Exists);
                        continue;
                    }
                    write = true;
                } else if (job.strategy == ConflictStrategy::Skip) {
                    job.progress.files_skipped++;
                    note_node(
                        job, NodeStatus::Skipped, target, target, Issue::Exists);
                    continue;
                } else if (job.strategy == ConflictStrategy::Overwrite) {
                    write = true;
                } else {
                    job.state = State::Failed;
                    job.error = "File already exists.";
                    note_node(
                        job, NodeStatus::Failed, target, target, Issue::Exists);
                    break;
                }
                if (!write)
                    continue;
            }
            bool made_ok = false;
            for (;;) {
                const auto made = create_empty_file(target);
                if (made) {
                    made_ok = true;
                    break;
                }
                const Issue issue = issue_code(made.error());
                const std::string detail = made.error().message.empty()
                    ? "Could not create the file."
                    : made.error().message;
                if (!is_skippable(issue)) {
                    job.state = State::Failed;
                    job.error = detail;
                    note_node(job, NodeStatus::Failed, target, target, issue);
                    break;
                }
                const IoAction action = ask_io(
                    job, id, issue, target, target, detail);
                note_io(job, action, target, target, issue);
                if (action == IoAction::Skip)
                    break;
                if (action == IoAction::Stop)
                    break;
            }
            if (made_ok) {
                job.progress.files_done++;
                note_node(job, NodeStatus::Ok, target, target);
            }
            if (job.state != State::Running)
                break;
            continue;
        }

        bool mask_blocks_rename = job.filter.mask != pm::filters::MaskKind::None
            || job.filter.use_npmignore
            || job.filter.use_dockerignore
            || job.filter.use_dotignore
            || !job.filter.rules.empty();
        if (mask_blocks_rename && !job.filter.mask_inverse) {
            const auto src_st = dest_stat(src);
            mask_blocks_rename = !src_st
                || src_st->is_dir
                || !filter_accepts(src, false, job.filter);
        }
        bool skip_fast_rename = job.into_dest;
        if (!skip_fast_rename && job.filter.skip_vcs) {
            const auto src_st = dest_stat(src);
            skip_fast_rename = src_st && src_st->is_dir && !src_st->is_link;
        }
        if (job.op == Op::Move
            && !skip_fast_rename
            && job.filter.include.empty()
            && job.filter.exclude.empty()
            && !mask_blocks_rename
            && classify(src) == Kind::None
            && classify(job.dest) == Kind::None) {
            const std::string leaf = leaf_name(src);
            const std::string dest = join_dest(job.dest, leaf);
            if (!leaf.empty() && !dest.empty()) {
                const auto dest_st = dest_stat(dest);
                if (dest_st && !dest_st->exists) {
                    const auto renamed = rename_uri(src, dest);
                    if (renamed) {
                        job.progress.collecting = false;
                        job.progress.files_done++;
                        if (job.progress.files_done > job.progress.files_total)
                            job.progress.files_total = job.progress.files_done;
                        job.progress.bytes += renamed->bytes;
                        note_node(job, NodeStatus::Ok, src, dest);
                        {
                            std::lock_guard lock(m_mu);
                            auto it = m_jobs.find(id);
                            if (it != m_jobs.end()) {
                                it->second.progress = job.progress;
                                emit_unlocked(it->second);
                            }
                        }
                        continue;
                    }
                }
            }
        }

        CollectHooks hooks;
        hooks.poll = [&]() { return checkpoint(job, id); };
        hooks.touch = [&](std::string_view path) {
            publish_collect(job, id, std::string(path), false);
        };
        hooks.visit = [&](std::string_view path, bool) {
            if (!checkpoint(job, id))
                return false;
            publish_collect(job, id, std::string(path), true);
            return true;
        };
        hooks.fault = [&](
                          Issue issue,
                          std::string_view fault_src,
                          std::string_view fault_dest,
                          std::string_view detail) {
            if (!checkpoint(job, id))
                return CollectAction::Stop;
            const std::string src_path(fault_src);
            const std::string dest_path(fault_dest);
            const std::string text(detail);
            if (!is_skippable(issue)) {
                job.state = State::Failed;
                job.error = text.empty() ? "Could not list the source." : text;
                note_node(job, NodeStatus::Failed, src_path, dest_path, issue);
                return CollectAction::Stop;
            }
            const IoAction action = ask_io(
                job, id, issue, src_path, dest_path, text);
            note_io(job, action, src_path, dest_path, issue);
            if (action == IoAction::Retry)
                return CollectAction::Retry;
            if (action == IoAction::Skip)
                return CollectAction::Skip;
            return CollectAction::Stop;
        };

        CollectResult collected;
        bool collected_ok = false;
        for (;;) {
            const auto source = dest_stat(src);
            if (job.into_dest && source && source->exists && source->is_dir)
                collected = collect_copy_at(src, job.dest, job.filter, hooks);
            else
                collected = collect_copy_nodes(src, job.dest, job.filter, hooks);
            if (collected.cancelled) {
                if (job.state == State::Running)
                    job.state = State::Cancelled;
                break;
            }
            if (collected.err.empty()) {
                collected_ok = true;
                break;
            }
            const Issue issue = collected.issue != Issue::None
                ? collected.issue
                : Issue::Failed;
            if (!is_skippable(issue)) {
                job.state = State::Failed;
                job.error = collected.err;
                note_node(job, NodeStatus::Failed, src, job.dest, issue);
                break;
            }
            const IoAction action = ask_io(
                job, id, issue, src, job.dest, collected.err);
            note_io(job, action, src, job.dest, issue);
            if (action == IoAction::Skip)
                break;
            if (action == IoAction::Stop)
                break;
        }
        if (!collected_ok) {
            if (job.state != State::Running)
                break;
            continue;
        }

        std::vector<CopyNode> nodes = std::move(collected.nodes);
        std::vector<CollectFault> faults = std::move(collected.faults);
        for (std::size_t fi = 0; fi < faults.size(); ++fi) {
            if (!checkpoint(job, id))
                break;
            const CollectFault fault = faults[fi];
            const Issue issue = fault.issue != Issue::None
                ? fault.issue
                : Issue::Failed;
            if (!is_skippable(issue)) {
                job.state = State::Failed;
                job.error = fault.detail.empty()
                    ? "Could not list the source."
                    : fault.detail;
                note_node(job, NodeStatus::Failed, fault.src, fault.dest, issue);
                break;
            }
            const std::string fault_dest =
                fault.dest.empty() ? job.dest : fault.dest;
            const IoAction action = ask_io(
                job,
                id,
                issue,
                fault.src,
                fault_dest,
                fault.detail);
            note_io(job, action, fault.src, fault_dest, issue);
            if (action == IoAction::Skip)
                continue;
            if (action == IoAction::Stop)
                break;
            CollectResult more = collect_copy_at(
                fault.src, fault.dest, job.filter, hooks);
            if (more.cancelled) {
                if (job.state == State::Running)
                    job.state = State::Cancelled;
                break;
            }
            nodes.insert(
                nodes.end(),
                more.nodes.begin(),
                more.nodes.end());
            faults.insert(
                faults.end(),
                more.faults.begin(),
                more.faults.end());
        }
        if (job.state != State::Running)
            break;

        struct DirStamp {
            std::string src;
            std::string dest;
            FileTimes times;
        };
        std::vector<DirStamp> dir_stamps;
        if ((job.op == Op::Copy || job.op == Op::Move)
            && job.strategy != ConflictStrategy::Append) {
            for (const auto& node : nodes) {
                if (!node.is_dir)
                    continue;
                const auto captured = capture_times(node.src);
                if (!captured) {
                    job.state = State::Failed;
                    job.error = captured.error().message.empty()
                        ? "Could not read the source timestamps."
                        : captured.error().message;
                    note_node(
                        job,
                        NodeStatus::Failed,
                        node.src,
                        node.dest,
                        issue_code(captured.error()));
                    break;
                }
                if (captured->created_ns || captured->modified_ns)
                    dir_stamps.push_back({node.src, node.dest, *captured});
            }
        }
        if (job.state != State::Running)
            break;

        {
            const auto dest_dir = ensure_dir(job.dest);
            if (!dest_dir) {
                job.state = State::Failed;
                job.error = dest_dir.error().message.empty()
                    ? "Could not create the destination folder."
                    : dest_dir.error().message;
                note_node(
                    job,
                    NodeStatus::Failed,
                    src,
                    job.dest,
                    issue_code(dest_dir.error()));
                break;
            }
        }

        {
            std::uint64_t files = 0;
            for (const auto& node : nodes) {
                if (!node.is_dir)
                    ++files;
            }
            job.progress.files_total =
                files + job.progress.files_skipped;
            if (job.progress.files_total == 0)
                job.progress.files_total = 1;
            job.progress.collecting = false;
            {
                std::lock_guard lock(m_mu);
                auto it = m_jobs.find(id);
                if (it != m_jobs.end()) {
                    it->second.progress = job.progress;
                    emit_unlocked(it->second);
                }
            }
        }

        std::unordered_map<std::string, DoneMark> restored;
        if (const auto log = task_log(job))
            restored = log->marks;
        std::unordered_set<std::string> done_fast;
        job.done_src.clear();
        job.progress.files_done = 0;
        {
            std::lock_guard lock(m_mu);
            auto it = m_jobs.find(id);
            if (it != m_jobs.end())
                it->second.done_src.clear();
        }
        for (const auto& node : nodes) {
            if (!checkpoint(job, id))
                break;
            if (node.is_dir) {
                bool made_ok = false;
                for (;;) {
                    const auto made = ensure_dir(node.dest);
                    if (made) {
                        made_ok = true;
                        break;
                    }
                    const std::string detail = made.error().message.empty()
                        ? "Could not create the destination folder."
                        : made.error().message;
                    const Issue issue = issue_code(made.error());
                    if (!is_skippable(issue)) {
                        job.state = State::Failed;
                        job.error = detail;
                        note_node(job, NodeStatus::Failed, node.src, node.dest, issue);
                        break;
                    }
                    const IoAction action = ask_io(
                        job, id, issue, node.src, node.dest, detail);
                    note_io(job, action, node.src, node.dest, issue);
                    if (action == IoAction::Skip)
                        break;
                    if (action == IoAction::Stop)
                        break;
                }
                if (!made_ok && job.state != State::Running)
                    break;
                continue;
            }
            if (done_fast.count(node.src) != 0)
                continue;
            if (const auto mark = restored.find(node.src); mark != restored.end()) {
                const Hold hold = completion_holds(node.src, mark->second);
                if (hold == Hold::Keep) {
                    job.done_src.push_back(node.src);
                    done_fast.insert(node.src);
                    job.progress.files_done++;
                    std::lock_guard lock(m_mu);
                    auto it = m_jobs.find(id);
                    if (it != m_jobs.end()) {
                        it->second.done_src.push_back(node.src);
                        it->second.progress.files_done = job.progress.files_done;
                    }
                    continue;
                }
                if (hold == Hold::Unavailable
                    || job.strategy == ConflictStrategy::Append
                    || job.strategy == ConflictStrategy::Reget) {
                    job.state = State::Paused;
                    job.pause_requested = true;
                    job.error = hold == Hold::Unavailable
                        ? "Could not check a file that was already copied."
                        : "A partly copied file changed. It was not appended again.";
                    break;
                }
                restored.erase(mark);
            }

            std::string dest_file = node.dest;
            job.progress.file_name = leaf_name(node.src);
            if (job.progress.file_name.empty())
                job.progress.file_name = node.src;

            Result<FileObservation> dest;
            bool dest_ready = false;
            for (;;) {
                dest = dest_stat(dest_file);
                if (dest || dest.error().message.empty()
                    || classify(dest_file) == Kind::None) {
                    dest_ready = true;
                    break;
                }
                const Issue issue = issue_code(dest.error());
                if (!is_skippable(issue)) {
                    job.state = State::Failed;
                    job.error = dest.error().message;
                    note_node(job, NodeStatus::Failed, node.src, dest_file, issue);
                    break;
                }
                const IoAction action = ask_io(
                    job, id, issue, node.src, dest_file, dest.error().message);
                note_io(job, action, node.src, dest_file, issue);
                if (action == IoAction::Skip)
                    break;
                if (action == IoAction::Stop)
                    break;
            }
            if (!dest_ready) {
                if (job.state != State::Running)
                    break;
                continue;
            }

            CopyWriteMode write_mode = CopyWriteMode::Create;
            if (dest && dest->exists) {
                bool skip_node = false;
                while (dest && dest->exists && dest->is_dir && !node.is_dir) {
                    const std::string detail = "Cannot overwrite directory.";
                    const IoAction action = ask_io(
                        job, id, Issue::PathInvalid, node.src, dest_file, detail);
                    note_io(job, action, node.src, dest_file, Issue::PathInvalid);
                    if (action == IoAction::Retry) {
                        dest = dest_stat(dest_file);
                        continue;
                    }
                    if (action == IoAction::Skip)
                        skip_node = true;
                    break;
                }
                if (skip_node)
                    continue;
                if (dest && dest->exists && dest->is_dir && !node.is_dir)
                    break;
                if (dest && dest->exists) {
                ConflictStrategy decision = job.strategy;
                if (job.mode == ConflictMode::Manual
                    && job.strategy != ConflictStrategy::Overwrite
                    && job.strategy != ConflictStrategy::Skip
                    && job.strategy != ConflictStrategy::IfNewer
                    && job.strategy != ConflictStrategy::Append
                    && job.strategy != ConflictStrategy::Reget) {
                    Conflict conflict;
                    conflict.issue = Issue::Exists;
                    conflict.source = node.src;
                    conflict.destination = dest_file;
                    conflict.suggested = suggest_rename(dest_file);
                    conflict.destination_size = dest->size;
                    conflict.destination_is_dir = dest->is_dir;
                    const auto src_info = dest_stat(node.src);
                    if (src_info)
                        conflict.source_size = src_info->size;
                    else
                        conflict.source_size = node.size;
                    const Decision chosen = wait_decision(id, std::move(conflict));
                    if (chosen == Decision::Cancel || chosen == Decision::Error) {
                        job.state = chosen == Decision::Cancel
                            ? State::Cancelled
                            : State::Failed;
                        if (job.state == State::Failed)
                            job.error = "Conflict at " + dest_file;
                        note_node(
                            job,
                            job.state == State::Cancelled
                                ? NodeStatus::Cancelled
                                : NodeStatus::Failed,
                            node.src,
                            dest_file,
                            Issue::Exists);
                        break;
                    }
                    {
                        std::lock_guard lock(m_mu);
                        auto it = m_jobs.find(id);
                        if (it != m_jobs.end())
                            job.strategy = it->second.strategy;
                    }
                    if (!apply_decision(job, chosen, dest_file)) {
                        if (chosen == Decision::SkipAll) {
                            std::lock_guard lock(m_mu);
                            spread_batch(job);
                        }
                        job.progress.files_skipped++;
                        note_node(
                            job,
                            chosen == Decision::Cancel
                                ? NodeStatus::Cancelled
                                : NodeStatus::Skipped,
                            node.src,
                            dest_file,
                            Issue::Exists);
                        continue;
                    }
                    {
                        std::lock_guard lock(m_mu);
                        auto it = m_jobs.find(id);
                        if (it != m_jobs.end())
                            it->second.strategy = job.strategy;
                        if (chosen == Decision::OverwriteAll
                            || chosen == Decision::SkipAll
                            || chosen == Decision::IfNewerAll)
                            spread_batch(job);
                    }
                    decision = job.strategy;
                    if (chosen == Decision::Overwrite || chosen == Decision::OverwriteAll)
                        decision = ConflictStrategy::Overwrite;
                    if (chosen == Decision::IfNewer || chosen == Decision::IfNewerAll)
                        decision = ConflictStrategy::IfNewer;
                    if (chosen == Decision::Rename)
                        decision = ConflictStrategy::Rename;
                    if (chosen == Decision::Append)
                        decision = ConflictStrategy::Append;
                    if (chosen == Decision::Reget)
                        decision = ConflictStrategy::Reget;
                }

                if (decision == ConflictStrategy::Skip) {
                    job.progress.files_skipped++;
                    note_node(job, NodeStatus::Skipped, node.src, dest_file, Issue::Exists);
                    continue;
                }
                if (decision == ConflictStrategy::IfNewer) {
                    const auto src_info = dest_stat(node.src);
                    const std::int64_t src_mtime = src_info ? src_info->mtime : 0;
                    const bool skip = should_skip_if_newer(*dest, src_info);
                    logger::info(std::string("[sync] if-newer ") + node.src
                        + " src_s=" + std::to_string(src_mtime)
                        + " dest_s=" + std::to_string(dest->mtime)
                        + (skip ? " skip" : " copy"));
                    if (skip) {
                        job.progress.files_skipped++;
                        note_node(job, NodeStatus::Skipped, node.src, dest_file, Issue::Exists);
                        job.done_src.push_back(node.src);
                        done_fast.insert(node.src);
                        const auto seen = source_identity(node.src);
                        const bool sized = dest && dest->size_known;
                        task_note(job, node.src, dest_file, seen, sized ? dest->size : 0, sized);
                        continue;
                    }
                }
                if (decision == ConflictStrategy::Error) {
                    job.state = State::Failed;
                    job.error = "Conflict at " + dest_file;
                    note_node(job, NodeStatus::Failed, node.src, dest_file, Issue::Exists);
                    break;
                }
                if (decision == ConflictStrategy::Rename
                    && dest_file == node.dest) {
                    const std::string suggested = suggest_rename(dest_file);
                    if (suggested.empty()) {
                        job.state = State::Failed;
                        job.error = "Could not rename past the existing file.";
                        note_node(job, NodeStatus::Failed, node.src, dest_file, Issue::Failed);
                        break;
                    }
                    dest_file = suggested;
                }
                write_mode = write_mode_for(decision);
                if (job.op == Op::Move && write_mode == CopyWriteMode::Reget) {
                    job.state = State::Failed;
                    job.error = "Reget is not available for a move.";
                    note_node(job, NodeStatus::Failed, node.src, dest_file, Issue::Failed);
                    break;
                }
                }
            }

            Result<Receipt> copied;
            bool copied_ok = false;
            const SourceIdentity transferred = source_identity(node.src);
            const SourceIdentity before = (job.op == Op::Move && !node.is_dir)
                ? transferred
                : SourceIdentity{};
            for (;;) {
                copied = copy_file(
                    node.src,
                    dest_file,
                    [&](std::uint64_t have, std::uint64_t total) {
                        std::lock_guard lock(m_mu);
                        auto it = m_jobs.find(id);
                        if (it == m_jobs.end())
                            return;
                        it->second.progress.file_bytes = have;
                        it->second.progress.file_bytes_total = total;
                        it->second.progress.file_name = job.progress.file_name;
                        emit_progress_unlocked(it->second, false);
                    },
                    [&]() {
                        std::lock_guard lock(m_mu);
                        auto it = m_jobs.find(id);
                        return it == m_jobs.end()
                            || it->second.state == State::Cancelled;
                    },
                    write_mode,
                    job.policy.verify_dest);
                if (!copied && copied.error().cancelled) {
                    job.state = State::Cancelled;
                    note_node(job, NodeStatus::Cancelled, node.src, dest_file);
                    break;
                }
                if (copied) {
                    copied_ok = true;
                    break;
                }
                const std::string detail = copied.error().message.empty()
                    ? "Copy failed."
                    : copied.error().message;
                const Issue issue = issue_code(copied.error());
                if (!is_skippable(issue)) {
                    job.state = State::Failed;
                    job.error = detail;
                    note_node(job, NodeStatus::Failed, node.src, dest_file, issue);
                    break;
                }
                const IoAction action = ask_io(
                    job, id, issue, node.src, dest_file, detail);
                note_io(job, action, node.src, dest_file, issue);
                if (action == IoAction::Skip)
                    break;
                if (action == IoAction::Stop)
                    break;
            }
            if (!copied_ok) {
                if (job.state != State::Running)
                    break;
                continue;
            }
            note_node(job, NodeStatus::Ok, node.src, dest_file);
            job.progress.files_done++;
            job.progress.bytes += copied->bytes;
            {
                std::lock_guard lock(m_mu);
                auto it = m_jobs.find(id);
                if (it != m_jobs.end()) {
                    it->second.progress = job.progress;
                    emit_unlocked(it->second);
                }
            }
            if (job.op == Op::Move && !node.is_dir) {
                const SourceIdentity after = source_identity(node.src);
                if (!same_source(before, after)) {
                    job.state = State::Failed;
                    job.error = "The source changed during the copy. Both files were kept.";
                    note_node(job, NodeStatus::Failed, node.src, dest_file, Issue::Failed);
                    break;
                }
                if (!remove_source(job, id, node.src, dest_file, false, after))
                    break;
            }
            job.done_src.push_back(node.src);
            done_fast.insert(node.src);
            const auto placed = dest_stat(dest_file);
            const std::uint64_t dest_bytes = placed && placed->size_known ? placed->size : copied->bytes;
            task_note(job, node.src, dest_file, transferred, dest_bytes, true);
            {
                std::lock_guard lock(m_mu);
                auto it = m_jobs.find(id);
                if (it != m_jobs.end()) {
                    it->second.done_src.push_back(node.src);
                    it->second.progress = job.progress;
                }
            }
        }
        if (job.op == Op::Move && job.state == State::Running) {
            for (auto it = nodes.rbegin(); it != nodes.rend(); ++it) {
                if (!it->is_dir || !it->remove_after)
                    continue;
                if (!checkpoint(job, id))
                    break;
                if (!remove_source(job, id, it->src, it->dest, true))
                    break;
            }
        }
        if (job.state == State::Running) {
            for (auto it = dir_stamps.rbegin(); it != dir_stamps.rend(); ++it) {
                const auto applied = apply_times(it->dest, it->times);
                if (!applied) {
                    job.state = State::Failed;
                    job.error = applied.error().message.empty()
                        ? "Could not keep the source timestamps."
                        : applied.error().message;
                    note_node(
                        job,
                        NodeStatus::Failed,
                        it->src,
                        it->dest,
                        issue_code(applied.error()));
                    break;
                }
            }
        }
        if (job.state != State::Running)
            break;
    }

    if (job.state == State::Running)
        job.state = State::Done;
    if (job.op == Op::Compress && job.state == State::Done) {
        const std::string leaf = leaf_name(job.dest);
        if (!leaf.empty())
            job.progress.file_name = leaf;
        if (job.progress.files_total > 0)
            job.progress.files_done = job.progress.files_total;
    }
    {
        std::lock_guard lock(m_mu);
        auto it = m_jobs.find(id);
        if (it == m_jobs.end())
            return;
        if (it->second.state == State::Cancelled && job.state != State::Failed) {
            if (!job.error.empty())
                it->second.error = job.error;
            it->second.progress = job.progress;
            it->second.nodes = job.nodes;
            it->second.done_src = job.done_src;
            if (!m_shutdown) {
                task_flush_job(it->second);
                task_remove(it->second);
            }
            emit_unlocked(it->second);
            return;
        }
        it->second.state = job.state;
        it->second.error = job.error;
        it->second.progress = job.progress;
        it->second.nodes = job.nodes;
        it->second.done_src = job.done_src;
        it->second.pause_requested = false;
        if (!m_shutdown) {
            if (is_terminal(it->second.state)) {
                task_flush_job(it->second);
                task_remove(it->second);
            } else {
                task_write(it->second);
            }
        }
        emit_unlocked(it->second);
    }
    m_cv.notify_all();
}

} // namespace pm::vfs::ops
