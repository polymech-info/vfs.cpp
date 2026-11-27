#pragma once

namespace pm::vfs {

class Runtime;

/// Register ftp, ssh, archive, and local backends when their implementations are linked.
/// Idempotent per backend name.
void register_builtin_backends(Runtime& runtime);

/// One-shot builtin registration on the process default runtime (transfer / CLI paths).
void ensure_transfer_backends();

} // namespace pm::vfs