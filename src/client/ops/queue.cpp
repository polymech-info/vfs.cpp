#include <pm/vfs/ops/queue.hpp>

#include "core/path_action.hpp"
#include "fs/path_sanitizer.hpp"
#include "fs/mask.hpp"
#include <pm/vfs/archive/archive.hpp>
#include <pm/vfs/ops/copy.hpp>
#include <pm/vfs/register_builtins.hpp>
#include <pm/vfs/uri.hpp>

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <mutex>
#include "string/string_utils.hpp"

namespace pm::vfs::ops {
namespace {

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
    case ConflictStrategy::Error:
    case ConflictStrategy::Overwrite:
    case ConflictStrategy::Skip:
    case ConflictStrategy::Rename:
    case ConflictStrategy::IfNewer:
        break;
    }
    return CopyWriteMode::Replace;
}

bool should_skip_if_newer(const DestInfo& dest, const DestInfo& src)
{
    if (dest.mtime == 0 || src.mtime == 0)
        return false;
    return src.mtime <= dest.mtime;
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
    bool leftover_ok)
{
    for (;;) {
        const CopyResult gone = remove_uri(src);
        if (gone.ok)
            return true;
        if (gone.issue == Issue::NotFound)
            return true;
        if (leftover_ok && gone.issue == Issue::Failed)
            return true;
        const std::string detail = gone.err.empty()
            ? "Could not remove the source."
            : gone.err;
        const Issue issue = gone.issue != Issue::None
            ? gone.issue
            : Issue::Failed;
        if (!is_skippable(issue)) {
            job.state = State::Failed;
            job.error = detail;
            note_node(job, NodeStatus::Failed, src, dest, issue);
            return false;
        }
        const IoAction action = ask_io(job, id, issue, src, dest, detail);
        note_io(job, action, src, dest, issue);
        if (action == IoAction::Skip)
            return true;
        if (action == IoAction::Stop)
            return false;
    }
}

Queue& Queue::instance()
{
    static Queue queue;
    return queue;
}

Queue::~Queue()
{
    {
        std::lock_guard lock(m_mu);
        m_listener = {};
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

void Queue::emit_unlocked(const Job& job)
{
    if (m_listener)
        m_listener(job);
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
        // ~8–10 Hz: still update when only byte counts move (unknown total → pct stays -1).
        constexpr auto k_min_gap = std::chrono::milliseconds(100);
        if (pct == gate.last_pct
            && job.progress.file_bytes == gate.last_bytes
            && now - gate.last < k_min_gap) {
            return;
        }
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
        run_job(id);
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
            m_cv.wait(lock, [&]() {
                return m_stop || !m_pending.empty();
            });
            if (m_stop && m_pending.empty())
                return;
            if (m_pending.empty())
                continue;
            id = m_pending.front();
            m_pending.pop_front();
            const auto chosen = m_jobs.find(id);
            if (chosen != m_jobs.end()) {
                const Op op = chosen->second.op;
                const std::uint64_t batch = chosen->second.batch;
                // Multi-select copy/move/delete → one job per path, same batch.
                // Run those rows one-by-one; unrelated batches may still overlap.
                if (batch != 0
                    && (op == Op::Copy || op == Op::Move || op == Op::Delete)) {
                    bool sibling_running = false;
                    for (std::uint64_t rid : m_running) {
                        if (rid == id)
                            continue;
                        const auto other = m_jobs.find(rid);
                        if (other != m_jobs.end() && other->second.batch == batch) {
                            sibling_running = true;
                            break;
                        }
                    }
                    if (sibling_running) {
                        m_pending.push_back(id);
                        m_cv.wait_for(lock, std::chrono::milliseconds(50), [&]() {
                            return m_stop;
                        });
                        continue;
                    }
                }
                if (chosen->second.policy.wait_for_others) {
                    bool blocked = false;
                    for (const auto& row : m_jobs) {
                        if (row.first == id)
                            continue;
                        const Op rowOp = row.second.op;
                        if (rowOp != Op::Copy && rowOp != Op::Move && rowOp != Op::Delete)
                            continue;
                        const State state = row.second.state;
                        if (state == State::Running
                            || state == State::Paused
                            || state == State::PausedForConflict
                            || m_running.count(row.first) != 0) {
                            blocked = true;
                            break;
                        }
                    }
                    if (!blocked) {
                        for (std::uint64_t pending_id : m_pending) {
                            const auto pending = m_jobs.find(pending_id);
                            if (pending == m_jobs.end() || pending->second.policy.wait_for_others)
                                continue;
                            const Op rowOp = pending->second.op;
                            if (rowOp == Op::Copy || rowOp == Op::Move || rowOp == Op::Delete) {
                                blocked = true;
                                break;
                            }
                        }
                    }
                    if (blocked) {
                        m_pending.push_back(id);
                        m_cv.wait_for(lock, std::chrono::milliseconds(200), [&]() {
                            return m_stop;
                        });
                        continue;
                    }
                }
            }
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
    if (it == m_jobs.end())
        return Decision::Cancel;
    it->second.state = State::PausedForConflict;
    it->second.conflict = std::move(conflict);
    m_decision_waits[id] = {};
    emit_unlocked(it->second);
    m_cv.wait(lock, [&]() {
        if (m_stop)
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
    const DestInfo existing = dest_stat(job.dest);
    if (existing.ok && existing.exists) {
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
                const Kind kind = classify(path);
                if (kind != Kind::None) {
                    fail(path, "Recycle Bin is only for local files. Enable Delete permanently.");
                    return false;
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
#else
                fail(path, "Recycle Bin is only supported on Windows. Enable Delete permanently.");
                return false;
#endif
            }
            std::error_code ec;
            if (tree)
                fs::remove_all(media::path::path_from_utf8(path), ec);
            else {
                const CopyResult gone = remove_uri(path);
                if (!gone.ok && gone.issue != Issue::NotFound) {
                    const IoAction action = recover(
                        path,
                        gone.issue,
                        gone.err.empty() ? "Could not delete." : gone.err);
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
        DestInfo st;
        for (;;) {
            st = dest_stat(path);
            if (st.ok)
                break;
            const IoAction action = recover(
                path,
                st.issue,
                st.err.empty() ? "Unable to read the source." : st.err);
            if (action == IoAction::Retry)
                continue;
            if (action == IoAction::Skip) {
                skipped_roots.push_back(fold_path(path));
                return true;
            }
            return false;
        }
        if (!st.exists || !st.is_dir)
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
        const DestInfo st = dest_stat(path);
        if (!st.ok || !st.exists)
            return true;
        if (!st.is_dir)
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
        DestInfo st;
        for (;;) {
            st = dest_stat(path);
            if (st.ok)
                break;
            const IoAction action = recover(
                path,
                st.issue,
                st.err.empty() ? "Unable to read the source." : st.err);
            if (action == IoAction::Retry)
                continue;
            return action == IoAction::Skip;
        }
        if (!st.exists)
            return true;
        const Kind kind = classify(path);
        if (kind != Kind::None) {
            if (job.filter.mask != pm::filters::MaskKind::None
                || job.filter.use_npmignore
                || job.filter.use_dockerignore
                || job.filter.use_dotignore
                || !job.filter.rules.empty()
                || !job.filter.include.empty()
                || !job.filter.exclude.empty()) {
                fail(path, "Delete masks apply to local folders.");
                return false;
            }
            return erase(path, false);
        }
        const FilterChoice choice = filter_choice(path, st.is_dir, job.filter);
        const bool plain = job.filter.mask == pm::filters::MaskKind::None
            && job.filter.include.empty()
            && job.filter.exclude.empty();
        const bool whole_tree = job.filter.rules.empty()
            && job.filter.include.empty()
            && job.filter.exclude.empty()
            && !job.filter.use_npmignore
            && !job.filter.use_dockerignore
            && !job.filter.use_dotignore;
        if (!st.is_dir)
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
            DestInfo st;
            bool st_ready = false;
            for (;;) {
                st = dest_stat(target);
                if (st.ok) {
                    st_ready = true;
                    break;
                }
                const Issue issue = st.issue != Issue::None ? st.issue : Issue::Failed;
                const std::string detail = st.err.empty()
                    ? "Could not inspect the destination."
                    : st.err;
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
                if (st.exists && st.is_dir) {
                    job.progress.files_done++;
                    note_node(job, NodeStatus::Ok, target, target);
                    continue;
                }
                if (st.exists && !st.is_dir) {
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
                    const CopyResult made = ensure_dir(target);
                    if (made.ok) {
                        made_ok = true;
                        break;
                    }
                    const Issue issue = made.issue != Issue::None
                        ? made.issue
                        : Issue::Failed;
                    const std::string detail = made.err.empty()
                        ? "Could not create the folder."
                        : made.err;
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

            if (st.exists && st.is_dir) {
                job.state = State::Failed;
                job.error = "A folder already exists at this path.";
                note_node(
                    job, NodeStatus::Failed, target, target, Issue::PathInvalid);
                break;
            }
            if (st.exists) {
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
                const CopyResult made = create_empty_file(target);
                if (made.ok) {
                    made_ok = true;
                    break;
                }
                const Issue issue = made.issue != Issue::None
                    ? made.issue
                    : Issue::Failed;
                const std::string detail = made.err.empty()
                    ? "Could not create the file."
                    : made.err;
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
            const DestInfo src_st = dest_stat(src);
            mask_blocks_rename = !src_st.ok
                || src_st.is_dir
                || !filter_accepts(src, false, job.filter);
        }
        if (job.op == Op::Move
            && job.filter.include.empty()
            && job.filter.exclude.empty()
            && !mask_blocks_rename
            && classify(src) == Kind::None
            && classify(job.dest) == Kind::None) {
            const std::string leaf = leaf_name(src);
            const std::string dest = join_dest(job.dest, leaf);
            if (!leaf.empty() && !dest.empty()) {
                const DestInfo dest_st = dest_stat(dest);
                if (dest_st.ok && !dest_st.exists) {
                    const CopyResult renamed = rename_uri(src, dest);
                    if (renamed.ok) {
                        job.progress.collecting = false;
                        job.progress.files_done++;
                        if (job.progress.files_done > job.progress.files_total)
                            job.progress.files_total = job.progress.files_done;
                        job.progress.bytes += renamed.bytes;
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

        {
            const CopyResult dest_dir = ensure_dir(job.dest);
            if (!dest_dir.ok) {
                job.state = State::Failed;
                job.error = dest_dir.err.empty()
                    ? "Could not create the destination folder."
                    : dest_dir.err;
                note_node(
                    job,
                    NodeStatus::Failed,
                    src,
                    job.dest,
                    dest_dir.issue != Issue::None ? dest_dir.issue : Issue::Failed);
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

        for (const auto& node : nodes) {
            if (!checkpoint(job, id))
                break;
            if (node.is_dir) {
                bool made_ok = false;
                for (;;) {
                    const auto made = ensure_dir(node.dest);
                    if (made.ok) {
                        made_ok = true;
                        break;
                    }
                    const std::string detail = made.err.empty()
                        ? "Could not create the destination folder."
                        : made.err;
                    const Issue issue = made.issue != Issue::None
                        ? made.issue
                        : Issue::Failed;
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

            std::string dest_file = node.dest;
            job.progress.file_name = leaf_name(node.src);
            if (job.progress.file_name.empty())
                job.progress.file_name = node.src;

            DestInfo dest;
            bool dest_ready = false;
            for (;;) {
                dest = dest_stat(dest_file);
                if (dest.ok || dest.err.empty()
                    || classify(dest_file) == Kind::None) {
                    dest_ready = true;
                    break;
                }
                const Issue issue = dest.issue != Issue::None
                    ? dest.issue
                    : Issue::Failed;
                if (!is_skippable(issue)) {
                    job.state = State::Failed;
                    job.error = dest.err;
                    note_node(job, NodeStatus::Failed, node.src, dest_file, issue);
                    break;
                }
                const IoAction action = ask_io(
                    job, id, issue, node.src, dest_file, dest.err);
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

            CopyWriteMode write_mode = CopyWriteMode::Replace;
            if (dest.ok && dest.exists) {
                if (dest.is_dir && !node.is_dir) {
                    const std::string detail = "Cannot overwrite directory.";
                    const IoAction action = ask_io(
                        job, id, Issue::PathInvalid, node.src, dest_file, detail);
                    note_io(job, action, node.src, dest_file, Issue::PathInvalid);
                    if (action == IoAction::Skip) {
                        job.progress.files_skipped++;
                        continue;
                    }
                    break;
                }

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
                    conflict.destination_size = dest.size;
                    conflict.destination_is_dir = dest.is_dir;
                    const DestInfo src_info = dest_stat(node.src);
                    if (src_info.ok)
                        conflict.source_size = src_info.size;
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
                    if (should_skip_if_newer(dest, dest_stat(node.src))) {
                        job.progress.files_skipped++;
                        note_node(job, NodeStatus::Skipped, node.src, dest_file, Issue::Exists);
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
            }

            CopyResult copied;
            bool copied_ok = false;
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
                    write_mode);
                if (copied.cancelled) {
                    job.state = State::Cancelled;
                    note_node(job, NodeStatus::Cancelled, node.src, dest_file);
                    break;
                }
                if (copied.ok) {
                    copied_ok = true;
                    break;
                }
                const std::string detail = copied.err.empty()
                    ? "Copy failed."
                    : copied.err;
                const Issue issue = copied.issue != Issue::None
                    ? copied.issue
                    : Issue::Failed;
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
            job.progress.bytes += copied.bytes;
            {
                std::lock_guard lock(m_mu);
                auto it = m_jobs.find(id);
                if (it != m_jobs.end()) {
                    it->second.progress = job.progress;
                    emit_unlocked(it->second);
                }
            }
            if (job.op == Op::Move
                && !remove_source(job, id, node.src, dest_file, false))
                break;
        }
        if (job.op == Op::Move && job.state == State::Running) {
            for (auto it = nodes.rbegin(); it != nodes.rend(); ++it) {
                if (!it->is_dir)
                    continue;
                if (!checkpoint(job, id))
                    break;
                if (!remove_source(job, id, it->src, it->dest, true))
                    break;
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
        it->second.state = job.state;
        it->second.error = job.error;
        it->second.progress = job.progress;
        it->second.nodes = job.nodes;
        it->second.pause_requested = false;
        emit_unlocked(it->second);
    }
    m_cv.notify_all();
}

} // namespace pm::vfs::ops
