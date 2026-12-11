// Shared layout of the optional same-vertex probe grid following the hybrid counters (u2).
#pragma once
#define SHARC_PAIR_OFFSET 16
#define SHARC_PAIR_WIDTH 128
#define SHARC_PAIR_HEIGHT 72
#define SHARC_PAIR_WORDS 24
#define SHARC_PAIR_MODE_FIRST 25
#define SHARC_PAIR_MODE_LAST 37
#define SHARC_PAIR_TRACE_FLAG 512
// GPU-only resolve inputs, indexed by the exact cache slot returned by the consumer lookup.
#define SHARC_PAIR_CAPACITY 262144u
#define SHARC_RESOLVE_WORDS 4u
#define SHARC_RESOLVE_OFFSET (SHARC_PAIR_OFFSET + SHARC_PAIR_WIDTH * SHARC_PAIR_HEIGHT * SHARC_PAIR_WORDS)
