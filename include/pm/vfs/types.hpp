#pragma once

#include "pm/vfs/error.hpp"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace pm::vfs {

struct Caller {
    std::string user_id;
};

/// Which Node fields are known. size/mtime 0 with the bit unset means unknown,
/// not an empty/epoch file.
enum MetadataField : std::uint32_t {
    META_TYPE = 1u << 0,
    META_SIZE = 1u << 1,
    META_MTIME = 1u << 2,
    META_MIME = 1u << 3,
};

enum class ListDetail : std::uint8_t {
    /// Name + type (+ path). Skip size/mtime/mime enrichment.
    Basic = 0,
    /// Full filesystem metadata for the returned page.
    Details = 1,
};

struct Node {
    std::string name;
    std::string path;
    std::uint64_t size = 0;
    std::int64_t mtime = 0;
    std::string mime;
    std::string parent;
    std::string type;
    std::uint32_t metadata_valid = 0;
};

struct MountInfo {
    std::string name;
};

struct Endpoint {
    std::string mount;
    std::string path;
};

struct Conflict {
    std::string source;
    std::string destination;
    std::string suggested_path;
};

struct CopyRequest {
    std::string operation = "copy";
    std::optional<Endpoint> source;
    std::vector<Endpoint> sources;
    Endpoint destination;
    std::string conflict_mode = "auto";
    std::string conflict_strategy = "error";
    std::vector<std::string> include;
    std::vector<std::string> exclude;
    bool exclude_default = true;
    /// Manual mode: called on each conflict and returns the strategy to apply
    /// (`skip`, `overwrite`, `rename`, `if_newer`, `error`, `cancel`).
    std::function<std::string(const Conflict&)> on_conflict;
};

struct CopyReport {
    int files_copied = 0;
    int files_skipped = 0;
    std::uint64_t bytes_copied = 0;
    std::string destination_path;
    std::optional<Conflict> conflict;
};

struct ListResult {
    Error error;
    std::vector<Node> entries;
    /// Opaque cursor for the next page (`after=<next>`). Empty when complete.
    std::string next;
    /// Short-lived directory snapshot id (same across pages until TTL / mutate).
    std::string snapshot;
    /// Matching entry count in the snapshot (before @c after / @c limit paging).
    std::size_t total = 0;
    /// Optional caller capabilities for this folder (`list`/`stat`/`read`/…).
    /// Empty when the backend does not advertise grants (local jail lists).
    std::vector<std::string> can;
};

struct NodeResult {
    Error error;
    Node node;
};

struct ReadResult {
    Error error;
    int status = 200;
    std::string body;
    std::string mime;
    std::uint64_t content_length = 0;
    std::string content_range;
    std::string accept_ranges = "bytes";
};

struct CopyResult {
    Error error;
    CopyReport report;
};

struct QuotaConfig {
    double default_mb = 100;
    std::uint64_t default_bytes = 100ull * 1024ull * 1024ull;
    bool unlimited = false;
};

struct Range {
    bool active = false;
    bool suffix = false;
    bool unsatisfiable = false;
    std::uint64_t start = 0;
    std::uint64_t end = 0;
};

/// Cancellation / live grant checks for long-running Store work.
struct OperationContext {
    std::function<bool()> still_granted;
    std::function<bool()> cancelled;
    /// Optional byte progress for materialize / long transfers.
    std::function<void(std::uint64_t done, std::uint64_t total)> on_progress;
    /// When set, phone/open_read may skip a remote stat (list/drive already knows).
    std::optional<std::uint64_t> known_size;
    std::optional<std::int64_t> known_mtime_ms;

    enum class Stop : std::uint8_t { None, Cancelled, Revoked };

    [[nodiscard]] Stop stop_reason() const
    {
        if (cancelled && cancelled())
            return Stop::Cancelled;
        if (still_granted && !still_granted())
            return Stop::Revoked;
        return Stop::None;
    }

    [[nodiscard]] bool should_stop() const { return stop_reason() != Stop::None; }
};

} // namespace pm::vfs
