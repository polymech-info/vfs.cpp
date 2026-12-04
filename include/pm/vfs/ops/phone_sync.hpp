#pragma once

#include <cstdint>
#include <string>

namespace pm::vfs::ops {

/// One scheduled sync. `dest` is a local folder or a `vfs://` URI the copy
/// client already understands. Progress is the queue's `Progress`.
struct PhoneSyncRequest {
    std::string profile;
    std::string src;
    std::string dest;
    bool two_way = false;
    /// `if-newer`, `overwrite`, `skip`, or any other strategy `sync` accepts.
    std::string conflict = "if-newer";
    bool stop_on_error = false;
    bool verify = false;
};

/// Starts the transfer on a worker thread and returns a handle. `0` means it
/// did not start; `err` says why. One run at a time.
[[nodiscard]] std::uint64_t phone_sync_start(const PhoneSyncRequest& request, std::string& err);

/// `{done, ok, error, copied, collecting, filesSeen, filesDone, filesSkipped, filesTotal, fileName}`.
[[nodiscard]] std::string phone_sync_poll(std::uint64_t handle);

void phone_sync_cancel(std::uint64_t handle);

} // namespace pm::vfs::ops
