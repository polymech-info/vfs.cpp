#include <pm/vfs/ops/transfer.hpp>

#include "core/command_variables.hpp"
#include "fs/mask.hpp"
#include "fs/glob_paths.hpp"
#include <pm/vfs/ops/copy.hpp>
#include <pm/vfs/ops/queue.hpp>
#include <pm/vfs/uri.hpp>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <nlohmann/json.hpp>
#include "fs/path_sanitizer.hpp"
#include "string/string_utils.hpp"

namespace fs = std::filesystem;

namespace pm::vfs::ops {
namespace {


std::string generic_path(std::string_view spec)
{
    std::string out;
    out.reserve(spec.size());
    for (char c : spec)
        out.push_back(c == '\\' ? '/' : c);
    return out;
}

std::string leaf_of(std::string_view spec)
{
    const std::string g = generic_path(spec);
    const auto slash = g.find_last_of('/');
    if (slash == std::string::npos)
        return g;
    if (slash + 1 >= g.size())
        return {};
    return g.substr(slash + 1);
}

bool glob_hits(std::string_view path, std::string_view pattern)
{
    const std::string path_g = generic_path(path);
    const std::string pat_g = generic_path(pattern);
    if (media::path_matches_path_glob(path_g, pat_g))
        return true;
    const std::string leaf = leaf_of(path_g);
    return !leaf.empty() && media::path_matches_path_glob(leaf, pat_g);
}

bool keep_source(std::string_view path, const FilterSpec& filter)
{
    for (const auto& pat : filter.exclude) {
        if (glob_hits(path, pat))
            return false;
    }
    if (filter.include.empty())
        return true;
    // Include matches files. Local folders are still walked (same as collect).
    if (classify(path) == pm::vfs::Kind::None) {
        std::error_code ec;
        if (fs::is_directory(media::path::path_from_utf8(std::string(path)), ec))
            return true;
    } else {
        return true;
    }
    for (const auto& pat : filter.include) {
        if (glob_hits(path, pat))
            return true;
    }
    return false;
}

bool mask_drops_file(std::string_view path, const FilterSpec& filter)
{
    if (filter.mask_inverse)
        return false;
    const bool active = filter.mask != pm::filters::MaskKind::None
        || filter.use_npmignore
        || filter.use_dockerignore
        || filter.use_dotignore
        || !filter.rules.empty();
    if (!active)
        return false;
    if (classify(path) != pm::vfs::Kind::None)
        return false;
    std::error_code ec;
    if (fs::is_directory(media::path::path_from_utf8(std::string(path)), ec))
        return false;
    return !filter_accepts(path, false, filter);
}

std::int64_t now_unix_ms()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

void stamp_start(TransferReport& report, const TransferRequest& req)
{
    report.total.user = req.user;
    if (report.total.start == 0)
        report.total.start = now_unix_ms();
}

void stamp_end(TransferReport& report)
{
    report.total.end = now_unix_ms();
}

bool is_create_op(Op op) noexcept
{
    return op == Op::Mkdir || op == Op::Touch;
}

void add_planned_nodes(TransferReport& report, const TransferRequest& req)
{
    report.nodes.clear();
    report.nodes.reserve(report.sources.size());
    for (const auto& src : report.sources) {
        NodeReport row;
        row.status = NodeStatus::Ok;
        row.src = src;
        row.dst = is_create_op(report.op)
            ? src
            : join_dest(report.dest, leaf_name(src));
        row.user = req.user;
        report.nodes.push_back(std::move(row));
    }
}

void collect_job_nodes(TransferReport& report)
{
    report.nodes.clear();
    for (const auto& job : report.jobs) {
        report.nodes.insert(
            report.nodes.end(), job.nodes.begin(), job.nodes.end());
    }
}

nlohmann::json extra_json(const std::map<std::string, std::string>& extra)
{
    nlohmann::json out = nlohmann::json::object();
    for (const auto& [key, value] : extra)
        out[key] = value;
    return out;
}

nlohmann::json node_json(const NodeReport& node)
{
    const char* err = issue_code(node.err);
    return {
        {"status", node_status_label(node.status)},
        {"src", node.src},
        {"dst", node.dst},
        {"err", (err && err[0]) ? nlohmann::json(err) : nlohmann::json(nullptr)},
        {"user", node.user.empty() ? nlohmann::json(nullptr) : nlohmann::json(node.user)},
        {"extra", extra_json(node.extra)},
    };
}

const char* state_name(State state)
{
    switch (state) {
    case State::Queued:
        return "queued";
    case State::Running:
        return "running";
    case State::Paused:
        return "paused";
    case State::PausedForConflict:
        return "paused";
    case State::Done:
        return "done";
    case State::Failed:
        return "failed";
    case State::Cancelled:
        return "cancelled";
    }
    return "unknown";
}

} // namespace

bool parse_conflict_strategy(
    std::string_view text,
    ConflictStrategy& out,
    std::string& err)
{
    err.clear();
    const std::string key = media::strutil::lower_ascii(std::string(text));
    if (key.empty() || key == "error") {
        out = ConflictStrategy::Error;
        return true;
    }
    if (key == "overwrite") {
        out = ConflictStrategy::Overwrite;
        return true;
    }
    if (key == "skip") {
        out = ConflictStrategy::Skip;
        return true;
    }
    if (key == "rename") {
        out = ConflictStrategy::Rename;
        return true;
    }
    if (key == "if-newer" || key == "if_newer" || key == "ifnewer") {
        out = ConflictStrategy::IfNewer;
        return true;
    }
    if (key == "append") {
        out = ConflictStrategy::Append;
        return true;
    }
    if (key == "reget" || key == "resume") {
        out = ConflictStrategy::Reget;
        return true;
    }
    err = "unknown conflict strategy: " + std::string(text)
        + " (error|overwrite|skip|rename|if-newer|append|reget)";
    return false;
}

bool parse_filter_rule(std::string_view text, FilterSpec::Rule& out, std::string& err)
{
    err.clear();
    const auto colon = text.find(':');
    if (colon == std::string_view::npos || colon == 0 || colon + 1 >= text.size()) {
        err = "a rule is include:GLOB or exclude:GLOB";
        return false;
    }
    const auto kind = text.substr(0, colon);
    const auto pattern = text.substr(colon + 1);
    if (kind == "include" || kind == "+")
        out.include = true;
    else if (kind == "exclude" || kind == "-")
        out.include = false;
    else {
        err = "a rule starts with include: or exclude:";
        return false;
    }
    out.enabled = true;
    out.pattern = std::string(pattern);
    return true;
}

std::string normalize_copy_uri(std::string_view spec, std::string& err)
{
    err.clear();
    if (spec.empty()) {
        err = "empty path";
        return {};
    }
    const std::string raw = media::expand_home_dir(std::string(spec));
    if (classify(raw) != pm::vfs::Kind::None)
        return raw;

    std::error_code ec;
    fs::path p = fs::absolute(media::path::path_from_utf8(raw), ec);
    if (ec) {
        err = ec.message();
        return {};
    }
    return media::path::path_to_utf8(p.lexically_normal());
}

std::vector<std::string> expand_sources(
    const std::vector<std::string>& specs,
    const FilterSpec& filter,
    std::string& err)
{
    err.clear();
    std::vector<std::string> out;
    for (const auto& spec : specs) {
        if (spec.empty())
            continue;
        const std::string raw = media::expand_home_dir(spec);
        if (classify(raw) != pm::vfs::Kind::None) {
            if (keep_source(raw, filter))
                out.push_back(raw);
            continue;
        }
        if (media::has_glob_tokens(raw)) {
            std::string glob_err;
            const auto matched = media::expand_input_paths(raw, glob_err);
            if (matched.empty()) {
                err = glob_err.empty() ? ("glob matched no files: " + raw) : glob_err;
                return {};
            }
            for (const auto& path : matched) {
                if (keep_source(path, filter) && !mask_drops_file(path, filter))
                    out.push_back(path);
            }
            continue;
        }

        std::string nerr;
        const std::string norm = normalize_copy_uri(raw, nerr);
        if (norm.empty()) {
            err = nerr.empty() ? ("not found: " + raw) : nerr;
            return {};
        }
        std::error_code ec;
        if (!fs::exists(media::path::path_from_utf8(norm), ec) || ec) {
            err = "not found: " + norm;
            return {};
        }
        if (keep_source(norm, filter) && !mask_drops_file(norm, filter))
            out.push_back(norm);
    }
    if (out.empty() && err.empty())
        err = "no sources";
    return out;
}

std::vector<std::string> expand_create_targets(
    const std::vector<std::string>& specs,
    std::string& err)
{
    err.clear();
    std::vector<std::string> out;
    for (const auto& spec : specs) {
        if (spec.empty())
            continue;
        const std::string raw = media::expand_home_dir(spec);
        if (classify(raw) != pm::vfs::Kind::None) {
            out.push_back(raw);
            continue;
        }
        if (media::has_glob_tokens(raw)) {
            err = "globs are not used for mkdir/touch: " + raw;
            return {};
        }
        std::string nerr;
        const std::string norm = normalize_copy_uri(raw, nerr);
        if (norm.empty()) {
            err = nerr.empty() ? ("invalid path: " + raw) : nerr;
            return {};
        }
        out.push_back(norm);
    }
    if (out.empty() && err.empty())
        err = "no destinations";
    return out;
}

bool apply_transfer_variables(TransferRequest& req, std::string& err)
{
    err.clear();
    if (req.context.cwd.empty()) {
        std::error_code cwd_ec;
        req.context.cwd = media::path::path_to_utf8(fs::current_path(cwd_ec));
    }
    media::commands::VariableMap vars = media::commands::make_variable_map(req.context);
    if (!req.extra.empty()
        && !media::commands::apply_variable_overrides(vars, req.extra, &err)) {
        return false;
    }

    auto resolve_one = [&](std::string& value) -> bool {
        if (value.find("${") == std::string::npos)
            return true;
        std::string resolve_err;
        value = media::commands::deep_resolve_variables(value, vars, &resolve_err);
        if (!resolve_err.empty()) {
            err = resolve_err;
            return false;
        }
        return true;
    };

    std::vector<std::string> expanded;
    expanded.reserve(req.sources.size());
    for (std::string spec : req.sources) {
        if (spec == "${CURRENT_SELECTION}") {
            for (const auto& path : req.context.selection_paths) {
                if (path.empty())
                    continue;
                std::string one = path;
                if (!resolve_one(one))
                    return false;
                expanded.push_back(std::move(one));
            }
            continue;
        }
        if (!resolve_one(spec))
            return false;
        if (!spec.empty())
            expanded.push_back(std::move(spec));
    }
    req.sources = std::move(expanded);

    if (!req.sources.empty())
        media::commands::apply_source_file_variables(
            vars, req.sources.front(), req.context.cwd);

    if (!resolve_one(req.dest))
        return false;
    for (auto& pat : req.filter.include) {
        if (!resolve_one(pat))
            return false;
    }
    for (auto& pat : req.filter.exclude) {
        if (!resolve_one(pat))
            return false;
    }
    for (auto& rule : req.filter.rules) {
        if (!resolve_one(rule.pattern))
            return false;
    }
    return true;
}

TransferReport plan_transfer(TransferRequest req)
{
    TransferReport report;
    report.dry_run = true;
    report.op = req.op;
    stamp_start(report, req);
    std::string var_err;
    if (!apply_transfer_variables(req, var_err)) {
        report.err = var_err.empty() ? "variable resolve failed" : var_err;
        stamp_end(report);
        return report;
    }
    if (is_create_op(req.op)) {
        std::vector<std::string> targets = req.sources;
        if (!req.dest.empty())
            targets.push_back(req.dest);
        std::string dest_err;
        report.sources = expand_create_targets(targets, dest_err);
        if (report.sources.empty()) {
            report.err = dest_err.empty() ? "no destinations" : dest_err;
            stamp_end(report);
            return report;
        }
        report.dest = report.sources.front();
        add_planned_nodes(report, req);
        report.ok = true;
        stamp_end(report);
        return report;
    }
    if (req.op == Op::Delete) {
        std::string src_err;
        report.sources = expand_sources(req.sources, req.filter, src_err);
        if (report.sources.empty()) {
            report.err = src_err.empty() ? "no sources" : src_err;
            stamp_end(report);
            return report;
        }
        report.dest.clear();
        report.ok = true;
        stamp_end(report);
        return report;
    }
    if (req.dest.empty()) {
        report.err = "missing destination folder";
        stamp_end(report);
        return report;
    }
    std::string dest_err;
    report.dest = normalize_copy_uri(req.dest, dest_err);
    if (report.dest.empty()) {
        report.err = dest_err.empty() ? "invalid destination" : dest_err;
        stamp_end(report);
        return report;
    }
    std::string src_err;
    report.sources = expand_sources(req.sources, req.filter, src_err);
    if (report.sources.empty()) {
        report.err = src_err.empty() ? "no sources" : src_err;
        stamp_end(report);
        return report;
    }
    add_planned_nodes(report, req);
    report.ok = true;
    stamp_end(report);
    return report;
}

TransferReport run_transfer(TransferRequest req)
{
    std::string var_err;
    if (!apply_transfer_variables(req, var_err)) {
        TransferReport report;
        report.op = req.op;
        report.err = var_err.empty() ? "variable resolve failed" : var_err;
        stamp_end(report);
        return report;
    }
    TransferReport report = plan_transfer(req);
    report.dry_run = false;
    if (!report.ok)
        return report;

    EnqueueOptions options;
    options.op = req.op;
    options.mode = req.mode;
    options.strategy = req.strategy;
    options.filter = req.filter;
    options.policy = req.policy;
    options.into_dest = req.into_dest;
    options.persist = req.persist;
    options.sync_task = req.sync_task;
    options.user = req.user;
    report.batch = Queue::instance().enqueue(
        report.sources, report.dest, options);
    if (report.batch == 0) {
        report.ok = false;
        report.err = "enqueue failed";
        stamp_end(report);
        return report;
    }
    report.ok = Queue::instance().wait_batch(report.batch);
    report.jobs = Queue::instance().snapshot_batch(report.batch);
    collect_job_nodes(report);
    if (!report.ok && report.err.empty()) {
        for (const auto& job : report.jobs) {
            if (job.state != State::Done && !job.error.empty()) {
                report.err = job.error;
                break;
            }
        }
        if (report.err.empty())
            report.err = std::string(op_label(req.op)) + " failed";
    }
    stamp_end(report);
    return report;
}

std::string transfer_report_to_json(const TransferReport& report)
{
    nlohmann::json jobs = nlohmann::json::array();
    std::uint64_t done = 0;
    std::uint64_t skipped = 0;
    for (const auto& job : report.jobs) {
        done += job.progress.files_done;
        skipped += job.progress.files_skipped;
        jobs.push_back({
            {"id", job.id},
            {"state", state_name(job.state)},
            {"src", job.src},
            {"dest", job.dest},
            {"filesDone", job.progress.files_done},
            {"filesSkipped", job.progress.files_skipped},
            {"error", job.error},
        });
    }
    nlohmann::json nodes = nlohmann::json::array();
    for (const auto& node : report.nodes)
        nodes.push_back(node_json(node));
    return nlohmann::json{
        {"ok", report.ok},
        {"dryRun", report.dry_run},
        {"op", op_label(report.op)},
        {"batch", report.batch},
        {"dest", report.dest},
        {"sources", report.sources},
        {"filesDone", done},
        {"filesSkipped", skipped},
        {"error", report.err},
        {"jobs", std::move(jobs)},
        {"nodes", std::move(nodes)},
        {"total",
         {
             {"start", report.total.start},
             {"end", report.total.end},
             {"user",
              report.total.user.empty()
                  ? nlohmann::json(nullptr)
                  : nlohmann::json(report.total.user)},
         }},
    }
        .dump();
}

} // namespace pm::vfs::ops
