// Own what the binary says about itself: its name, its version, and the compiler and
// instruction set it was built with.
//
// Upstream: misc.cpp (engine_version_info, compiler_info).

#ifndef MCFISH_VERSION_H
#define MCFISH_VERSION_H

#include <stddef.h>

#define ENGINE_NAME "mcfish"
#define ENGINE_VERSION "dev"
#define ENGINE_AUTHORS "the Stockfish developers (see AUTHORS file)"

// Bound the `compiler` block. Four fields, the widest of which is a compiler's own
// __VERSION__ string.
enum : size_t { COMPILER_INFO_MAX = 512 };

// Render the `compiler` block into BUF: a LEADING newline and exactly one trailing
// one, which is upstream's `compiler_info()` shape. The `compiler` command adds the
// blank line after it; `speedtest` embeds the block mid-report and adds nothing.
void version_compiler_info(char *buf, size_t buf_len);

#endif  // MCFISH_VERSION_H
