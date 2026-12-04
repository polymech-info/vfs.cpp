#pragma once

#include <pm/vfs/ops/copy.hpp>

#include <string>
#include <string_view>
#include <vector>

namespace pm::vfs::ops {

struct MtpFolderEntry {
    std::string uri;
    std::string name;
    bool is_dir = false;
};

struct MtpAdapter {
    Result<FileObservation> (*dest_stat)(std::string_view uri) = nullptr;
    Result<void> (*ensure_dir)(std::string_view uri) = nullptr;
    std::vector<MtpFolderEntry> (*list_children)(
        std::string_view folder,
        std::string& err,
        Issue& issue) = nullptr;
    Result<Receipt> (*copy_file)(
        std::string_view src,
        std::string_view dest_file,
        ByteProgress on_progress,
        CancelCheck cancel) = nullptr;
};

void set_mtp_adapter(MtpAdapter adapter);
[[nodiscard]] const MtpAdapter* mtp_adapter() noexcept;

} // namespace pm::vfs::ops
