#include <pm/vfs/ops/phone_sync.hpp>

#include "settings/settings_portable.hpp"
#include <pm/vfs/ops/queue.hpp>
#include <pm/vfs/ops/transfer.hpp>
#include <pm/vfs/ops/twoway.hpp>

#include <nlohmann/json.hpp>

#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>

namespace pm::vfs::ops {
namespace {

struct Slot {
    std::mutex mu;
    Progress progress;
    bool done = false;
    bool ok = false;
    std::string err;
    std::uint64_t copied = 0;
    std::thread worker;
};

std::mutex g_mu;
std::unordered_map<std::uint64_t, std::shared_ptr<Slot>> g_slots;
std::uint64_t g_next = 1;

std::uint64_t copied_of(const TransferReport& report)
{
    std::uint64_t n = 0;
    for (const auto& job : report.jobs)
        n += job.progress.files_done;
    return n;
}

void finish(const std::shared_ptr<Slot>& slot, bool ok, std::string err, std::uint64_t copied)
{
    if (Queue::external_cancel().load() && (err.empty() || err == "Cancelled"))
        err = "stopped";
    std::lock_guard lock(slot->mu);
    slot->ok = ok && err != "stopped";
    slot->err = std::move(err);
    slot->copied = copied;
    slot->done = true;
}

} // namespace

std::uint64_t phone_sync_start(const PhoneSyncRequest& request, std::string& err)
{
    err.clear();
    if (request.src.empty() || request.dest.empty()) {
        err = "missing";
        return 0;
    }
    std::shared_ptr<Slot> slot = std::make_shared<Slot>();
    std::uint64_t handle = 0;
    {
        std::lock_guard lock(g_mu);
        for (const auto& row : g_slots) {
            std::lock_guard slot_lock(row.second->mu);
            if (!row.second->done) {
                err = "a sync is already running";
                return 0;
            }
        }
        handle = g_next++;
        g_slots[handle] = slot;
    }

    Queue::external_cancel().store(false);
    Queue::instance().set_listener([slot](const Job& job) {
        std::lock_guard lock(slot->mu);
        slot->progress = job.progress;
    });

    slot->worker = std::thread([slot, request] {
        if (!request.profile.empty())
            media::portable_settings::set_profile_dir_override(request.profile);

        TransferRequest req;
        req.op = Op::Copy;
        req.mode = ConflictMode::Auto;
        req.strategy = ConflictStrategy::IfNewer;
        req.into_dest = true;
        req.sync_task = true;
        req.persist = true;
        req.sources = {request.src};
        req.dest = request.dest;
        req.policy.skip_errors = !request.stop_on_error;
        req.policy.verify_dest = request.verify;
        req.context.cwd = request.src;
        req.context.source_file = request.src;
        req.context.selection_paths = req.sources;

        if (!request.conflict.empty() && request.conflict != "if-newer") {
            std::string strategy_err;
            ConflictStrategy strategy = req.strategy;
            if (parse_conflict_strategy(request.conflict, strategy, strategy_err))
                req.strategy = strategy;
        }

        if (request.two_way) {
            const TwoWayReport report = run_two_way(std::move(req), false, false);
            const auto copied = static_cast<std::uint64_t>(report.copied_a_to_b + report.copied_b_to_a);
            finish(slot, report.ok, report.err, copied);
        } else {
            const TransferReport report = run_transfer(std::move(req));
            finish(slot, report.ok, report.err, copied_of(report));
        }
        Queue::instance().set_listener({});
    });
    return handle;
}

std::string phone_sync_poll(std::uint64_t handle)
{
    std::shared_ptr<Slot> slot;
    {
        std::lock_guard lock(g_mu);
        const auto found = g_slots.find(handle);
        if (found == g_slots.end())
            return nlohmann::json{{"done", true}, {"ok", false}, {"error", "missing"}}.dump();
        slot = found->second;
    }
    Progress progress;
    bool done = false;
    bool ok = false;
    std::string error;
    std::uint64_t copied = 0;
    {
        std::lock_guard lock(slot->mu);
        progress = slot->progress;
        done = slot->done;
        ok = slot->ok;
        error = slot->err;
        copied = slot->copied;
    }
    if (done && slot->worker.joinable())
        slot->worker.join();
    return nlohmann::json{
        {"done", done},
        {"ok", ok},
        {"error", error},
        {"copied", copied},
        {"collecting", progress.collecting},
        {"filesSeen", progress.files_seen},
        {"filesDone", progress.files_done},
        {"filesSkipped", progress.files_skipped},
        {"filesTotal", progress.files_total},
        {"fileName", progress.file_name},
        {"phase", progress.phase},
    }.dump();
}

void phone_sync_cancel(std::uint64_t handle)
{
    (void)handle;
    Queue::external_cancel().store(true);
    Queue::instance().cancel_all();
}

} // namespace pm::vfs::ops
