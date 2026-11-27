#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace pm::vfs::archive {

/// `archive:<filesystem path with />!/<inner posix path>`
/// Inner is empty at the archive root. `!/` splits the archive file from the
/// member path so Windows drive letters stay intact.
struct Location {
    std::filesystem::path archive;
    std::string inner;
};

struct Stat {
    bool ok = false;
    bool exists = false;
    bool is_dir = false;
    std::uint64_t size = 0;
    std::int64_t mtime = 0;
    std::string err;
};

struct Child {
    std::string name;
    bool is_dir = false;
    std::uint64_t size = 0;
    std::int64_t mtime = 0;
};

struct ListResult {
    bool ok = false;
    std::string err;
    std::vector<Child> children;
};

struct Result {
    bool ok = false;
    bool cancelled = false;
    std::string err;
    std::uint64_t bytes = 0;
};

/// One progress beat while a new archive is written. `file_index` is the
/// zero-based regular file currently being stored.
struct CreateTick {
    std::string_view name;
    std::uint64_t file_index = 0;
    std::uint64_t files_total = 0;
    std::uint64_t file_bytes = 0;
    std::uint64_t file_bytes_total = 0;
};

/// Return false to stop. The partial archive is deleted.
using CreateControl = std::function<bool(const CreateTick&)>;

/// `take` stores this path. `descend` still walks a directory so a later include can match a child.
struct WalkChoice {
    bool take = true;
    bool descend = true;
};

using WalkGate = std::function<WalkChoice(const std::filesystem::path& path, bool is_dir)>;

[[nodiscard]] bool is_uri(std::string_view uri) noexcept;
[[nodiscard]] bool is_uri(std::wstring_view uri) noexcept;

[[nodiscard]] bool is_browseable_file(const std::filesystem::path& path);
[[nodiscard]] bool is_browseable_file(std::wstring_view path);
/// Zip and tar (including .tar.gz / .tgz). Rar and 7z are read-only.
[[nodiscard]] bool is_writable_file(const std::filesystem::path& path);

[[nodiscard]] bool parse(std::string_view uri, Location& out);
[[nodiscard]] std::string format(const Location& location);
[[nodiscard]] std::string root_uri(const std::filesystem::path& archive);
[[nodiscard]] Location parent_of(Location location);
[[nodiscard]] Location child_of(Location location, std::string_view name);

[[nodiscard]] Stat stat(std::string_view uri);
[[nodiscard]] ListResult list(std::string_view folder_uri);
[[nodiscard]] Result extract_file(
    std::string_view uri,
    const std::filesystem::path& dest);
[[nodiscard]] Result add_file(
    std::string_view dest_uri,
    const std::filesystem::path& src);
/// New zip or tar. A selected file is stored under its filename. A selected
/// folder is stored under its folder name, including the files inside it.
[[nodiscard]] Result create(
    const std::filesystem::path& dest,
    const std::vector<std::filesystem::path>& sources,
    const CreateControl& control = {},
    const WalkGate& gate = {});
[[nodiscard]] Result add_empty_file(std::string_view dest_uri);
[[nodiscard]] Result ensure_dir(std::string_view uri);
[[nodiscard]] Result remove(std::string_view uri);
[[nodiscard]] Result rename(std::string_view from_uri, std::string_view to_uri);

} // namespace pm::vfs::archive
