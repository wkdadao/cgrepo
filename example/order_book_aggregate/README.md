# Order Book Aggregation: Scalar vs AVX2

C++20 / Linux x86-64 / GCC or Clang. This is a standalone educational benchmark, not a production trading engine.

## Build and run

```bash
g++ -std=c++20 -O3 -mavx2 -Wall -Wextra -Wpedantic order_book_aggregate.cpp -o aggregate
./aggregate
# Optional: pin to an available CPU and inspect assembly / counters
taskset -c <cpu> ./aggregate
perf stat -e cycles,instructions,branches,branch-misses,cache-misses ./aggregate
objdump -d -C aggregate | less
# Strict scalar comparison (GCC): disables loop and SLP auto-vectorization;
# explicit AVX2 intrinsics remain enabled.
g++ -std=c++20 -O3 -mavx2 -fno-tree-vectorize -fno-tree-slp-vectorize order_book_aggregate.cpp -o aggregate_no_auto
```

Requires AVX2 at runtime; no CPU dispatch. No third-party libraries.

## Implementations

| Function | Algorithm | Notes |
|---|---|---|
| reference | std::map full aggregation | correctness oracle |
| scalar_merge | linear K-way head scan | sorted inputs, up to 64 sources |
| unrolled8 | fixed-width scalar reduction + mask | up to 8 sources |
| heap_merge | priority-queue K-way merge | dynamically allocated heap |
| avx_merge | AVX2 horizontal max + equal mask + bit iteration | up to 64 sources |
| grid_scalar | dense tick grid, scalar source loop | compiler may auto-vectorize |
| grid_avx | SIMD across price ticks | four independent accumulators, 64-bit quantity |
| eligible_qty | SIMD across LPs at one price | mask lanes are zero or all ones |
| sort_top1 | 8-lane bitonic sorting network | only each LP's best quote, not full-depth book |
| merge_two | streaming AVX2 bitonic merge | merge two sorted runs, retain carry block |
| merge_tree | pairwise SIMD merge tree | truncates to K distinct levels per node |
| Incremental::set | absolute quantity delta update | O(1), single writer |
| Incremental::batch | contiguous AVX2 delta update | scalar occupancy maintenance |
| Incremental::top | two-level bitmap traversal | skip empty 64-price words |

Across instruments: the same independent-lane grid-addition idea applies if arrays are laid out by instrument at a fixed relative level. It is not a separate implementation here; it requires an instrument-specific mapping and batching policy.

## Invariants and contracts

- Bid side only: each source has unique, strictly descending signed 32-bit integer ticks. INT32_MIN is reserved for padding. Valid asks can be mapped to descending keys by negating ticks, provided neither representation collides with the sentinel.
- Quantity is positive on stored levels; zero means absent in grids. All quantities, totals and intermediate differences fit signed 64 bits. All prices use the same tick grid.
- Top K means K **distinct prices**, summing every source quantity at an output price, including the last output price.
- All source views remain stable during the query. Incremental grid has single-writer ownership; no concurrent readers or versioning are implemented. Indices and grid dimensions are caller preconditions unless explicitly checked.
- No LP eligibility, credit, stale-quote or executable-liquidity logic is implied by arithmetic summation. eligible_qty illustrates binary eligibility only.

## Why these SIMD variants differ

- Head merge: SIMD search, scalar cursor advance. The next best price depends on the previous cursor update; reduction and mask extraction are on the critical path.
- Dense grid: independent lanes across prices, no horizontal reduction. Four accumulators reduce the dependency chain. A large sparse range wastes memory bandwidth.
- Sorting network: six fixed compare-exchange stages for eight keys. Strict comparisons keep equal-price payloads distinct; indices travel with keys and 64-bit quantities are materialized afterwards.
- Bitonic merge: reverse the second sorted block, apply three stages, emit the high four and retain the low four. Refill from the source with the higher next head. The reducer combines duplicate prices even across blocks. Intermediate top-K truncation is safe because a discarded price has at least K strictly better distinct prices in its own subtree.
- Incremental: old contribution is removed and the new one added. Bitmap metadata changes only on zero/nonzero transitions at the word-summary level. SIMD batch operates on contiguous independent ticks; random repeated indices cannot be blindly gather/add/scatter'ed.

## Correctness and benchmark

Tests: 2,500 randomized cases against the map oracle, empty inputs and output spans, duplicate prices across sources, SIMD tails, single and batch updates, bitmap transitions across summary words, and all 256 binary patterns for the eight-lane sorting network with payload preservation. Eligibility mask test included.

Benchmark: 4/8/16/32 sources, up to 32 unique levels per source, tick ranges 64 and 1024, K=10, 128 deterministic snapshots, 20,000 timed iterations per variant. Dense grid construction is excluded; merge tree includes allocations and copying. Incremental updates are a different workload, not an apples-to-apples speedup over snapshot rebuilds. The batch comparison uses identical patch streams. Sorting-network Top1 and eligibility are correctness-tested but not separately timed.

See benchmark.txt for one measured run on Intel Xeon Platinum 8573C, GCC 14.2.0. Results are mean ns/op, not tail latency. The host was not isolated or CPU-pinned; frequency and scheduling may vary. Scalar baselines use normal optimizing compiler flags (auto-vectorization allowed). The explicit SIMD implementation is not necessarily faster. In particular, the allocating merge tree is a reference design, not tuned production code. Sanitizer run did not complete within the tool time limit, so no sanitizer pass is claimed.
