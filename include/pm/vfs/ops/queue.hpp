#pragma once

#include <pm/vfs/ops/copy.hpp>
#include <pm/vfs/ops/job.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <limits>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace pm::vfs::ops {

/// Process-wide transfer list. Worker pauses on conflict; UI/CLI call resolve.
class Queue {
public:
    using Listener = std::function<void(const Job&)>;

    static Queue& instance();

    std::uint64_t enqueue(
        std::vector<std::string> src,
        std::string dest,
        EnqueueOptions options = {});
    void cancel(std::uint64_t id);
    void cancel_all();
    bool pause(std::uint64_t id);
    bool resume(std::uint64_t id);
    void pause_all();
    void resume_all();
    bool resolve(std::uint64_t id, Decision decision);
    /// Block until every job in @p batch is Done / Failed / Cancelled.
    /// Returns true only when every job in the batch is Done.
    bool wait_batch(std::uint64_t batch);
    [[nodiscard]] std::vector<Job> snapshot() const;
    [[nodiscard]] std::vector<Job> snapshot_batch(std::uint64_t batch) const;

    void set_listener(Listener listener);
    /// Two-way sync copies outside a queue row. Hosts listening for [Progress]
    /// still receive it. Throttled the same way as a running job.
    void report(const Progress& progress);
    /// Set by a host that must stop a two-way scan. The queue's own cancel
    /// still stops a one-way batch.
    [[nodiscard]] static std::atomic<bool>& external_cancel();

private:
    Queue();
    ~Queue();
    Queue(const Queue&) = delete;
    Queue& operator=(const Queue&) = delete;

    void load_saved();
    void emit_unlocked(const Job& job);
    void emit_progress_unlocked(const Job& job, bool force);
    void ensure_worker();
    void worker_loop();
    void spawn_job(std::uint64_t id);
    void run_job(std::uint64_t id);
    Decision wait_decision(std::uint64_t id, Conflict conflict);
    void spread_batch(const Job& job);
    IoAction ask_io(
        Job& job,
        std::uint64_t id,
        Issue issue,
        const std::string& src,
        const std::string& dest,
        const std::string& detail);
    bool remove_source(
        Job& job,
        std::uint64_t id,
        const std::string& src,
        const std::string& dest,
        bool leftover_ok,
        const SourceIdentity& expected = {});
    bool hold_if_paused(Job& job, std::uint64_t id);
    bool checkpoint(Job& job, std::uint64_t id);
    /// Queue row update while a tree is being listed. `count` bumps files_seen.
    void publish_collect(Job& job, std::uint64_t id, const std::string& path, bool count);
    void run_compress(Job& job, std::uint64_t id);
    void run_delete(Job& job, std::uint64_t id);

    struct DecisionWait {
        bool have = false;
        Decision decision = Decision::Cancel;
    };
    struct ProgressGate {
        std::chrono::steady_clock::time_point last{};
        int last_pct = -2;
        std::uint64_t last_bytes = (std::numeric_limits<std::uint64_t>::max)();
    };

    /// Recursive so a listener can call back into the queue. emit releases it
    /// before the callback and takes it again before returning.
    mutable std::recursive_mutex m_mu;
    std::condition_variable_any m_cv;
    std::unordered_map<std::uint64_t, Job> m_jobs;
    std::deque<std::uint64_t> m_pending;
    std::uint64_t m_next = 0x5600000000000001ull;
    Listener m_listener;
    std::thread m_worker;
    bool m_stop = false;
    /// Set before shutdown writes paused copies. Later journal updates are ignored.
    bool m_shutdown = false;
    bool m_worker_started = false;
    /// Per-job conflict wait (parallel workers may pause independently).
    std::unordered_map<std::uint64_t, DecisionWait> m_decision_waits;
    /// Jobs currently executing on a worker thread.
    std::unordered_set<std::uint64_t> m_running;
    std::unordered_map<std::uint64_t, ProgressGate> m_progress_gate;
};

} // namespace pm::vfs::ops
