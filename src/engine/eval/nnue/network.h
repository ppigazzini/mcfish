// Own the NNUE network object: the load path, the UCI verify report, and the
// forward-pass entry the evaluation calls.
//
// The net is a runtime input, never embedded. A load walks the same three
// candidate directories upstream does — "<internal>", "", then the root
// directory — and stops at the first that produces a net whose header hash
// matches this build's architecture. A missing file, a truncated file, a version
// mismatch or a hash mismatch all leave the previously loaded net untouched and
// report failure; none of them may abort. Callers must therefore treat a loaded
// net as optional and consult network_verify before evaluating.
//
// Golden: src/nnue/network.cpp, src/nnue/network.h.
//
// Upstream: network.h:51 (class Network).

#ifndef MCFISH_NETWORK_H
#define MCFISH_NETWORK_H

#include "nnue_architecture.h"
#include "nnue_inference.h"

#include "../../board/position.h"

#include <stddef.h>
#include <stdint.h>

// Name the default net (EvalFileDefaultName, evaluate.h), a build constant. A net
// bump edits this one line.
#define NETWORK_DEFAULT_EVAL_FILE_NAME "nn-36f9fbc7c134.nnue"

// Carry the outcome of network_verify. MESSAGE is heap-allocated and may be nullptr
// when the allocation failed; release it with network_free_message.
typedef struct {
    bool should_exit;
    char *message;
} NetworkVerifyResult;

// Load the net named by EVALFILE_PATH, falling back to the default name when
// EVALFILE_PATH_LEN is 0. Search "<internal>", the working directory, then
// ROOT_DIRECTORY, concatenating the directory and the name with no separator
// inserted — ROOT_DIRECTORY must already end in one. Silent on failure: call
// network_verify to learn whether a usable net is resident.
void network_load(const char *root_directory,
                  size_t root_directory_len,
                  const char *evalfile_path,
                  size_t evalfile_path_len);

// Report whether the net EVALFILE_PATH names is the one that loaded, and render
// the message upstream prints for either outcome.
NetworkVerifyResult network_verify(const char *evalfile_path, size_t evalfile_path_len);

// Answer `export_net`, which upstream serves by writing out the net embedded in its
// binary (network.cpp, Network::export_embedded). mcfish embeds none -- load_internal's
// stub is upstream's NNUE_EMBEDDING_OFF blob -- so the answer is that build's: the line
// returned, and no file written. FILENAME is ignored, as that build ignores it.
const char *network_export_embedded(const char *filename);

// Release a NetworkVerifyResult message.
void network_free_message(char *message);

// ---- forward pass ------------------------------------------------------------

Value network_evaluate(const Position *pos, const NnueEvaluator *through);
NnueTraceOutput network_trace_evaluate(const Position *pos, const NnueEvaluator *through);

#endif  // MCFISH_NETWORK_H
