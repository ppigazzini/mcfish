// Own the NNUE forward pass: the accumulator transform followed by the per-bucket affine
// stack, for SFNNv18.
//
// The INVARIANT is that this module is pure compute. It reads the weights it is handed and
// the position, writes nothing but the caller's accumulator stack and refresh cache, and has
// no file I/O — so the net loader and the evaluation can be ported and gated separately.
//
// The layer stack, per bucket: fc_0 (affine 1024 -> 32, sparse) -> {ac_sqr_0, ac_0} ->
// fc_1 (affine 64 -> 32) -> {ac_sqr_1, ac_1} -> fc_2 (affine 128 -> 1), plus the skip term
// fc_0_out[30] - fc_0_out[31]. Weights are int8 in the scrambled layout, biases int32
// linear, WeightScaleBits = 6.
//
// Golden: the upstream `nnue/network.cpp`.

#ifndef MCFISH_NNUE_INFERENCE_H
#define MCFISH_NNUE_INFERENCE_H

#include <stddef.h>
#include <stdint.h>

#include "../../board/position.h"
#include "nnue_accumulator.h"
#include "nnue_ft.h"
#include "nnue_weight_storage.h"

// NNUE_LAYER_STACKS / NNUE_LAYERS_PER_STACK come from nnue_architecture.h,
// the single authority for the network dimensions.

typedef struct NnueTraceOutput {
    int32_t positional[NNUE_LAYER_STACKS];
    size_t correct_bucket;
    size_t layer_stacks;
} NnueTraceOutput;

// Name what one worker evaluates through: the copy of the net it reads, and the stack and
// cache it alone writes. It travels by address, so an evaluation passes one pointer.
typedef struct NnueEvaluator {
    const NnueWeights *net;
    NnueAccumulatorStack *stack;
    NnueRefreshCache *cache;
} NnueEvaluator;

// Neither function checks that the net is there: a caller must have loaded one.

// Evaluate POS through the bucket its piece count and queens select: the layer stack's
// output, scaled down to internal units. The net carries no PSQT term beside it.
Value nnue_inference_evaluate(const Position *pos, const NnueEvaluator *through);

// Evaluate POS through EVERY bucket, for the `eval` trace, and name the one the piece
// count and queens would have selected. The transform does not depend on the bucket, so
// it runs once.
NnueTraceOutput nnue_inference_trace_evaluate(const Position *pos, const NnueEvaluator *through);

#endif  // MCFISH_NNUE_INFERENCE_H
