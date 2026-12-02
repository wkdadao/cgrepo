# Real-Time Risk Engine (C++20)

A runnable teaching example of a multi-source, multi-dimensional asynchronous risk DAG. No external libraries.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
./build/real_time_risk
```

## Graph and ownership

```
Ingress / canonical journal (6 sources)
  +-> Position -> Currency Position -> USD Exposure --+
  |       +----------------> Valuation (USD PnL/gross)-+-> Account Risk
  +-> Market (price + FX) ------^--------^                    |
  +-> Config (mapping + limit) ------------------------> Book/Firm Risk
           +-----------------------------------------------> Limit Report
```

Each edge has its own bounded SPSC ring (one usable slot by default to exercise backpressure). Each stage owns its mutable state and is scheduled via nonblocking `async_run()`. A run processes at most one epoch. The input join checks identical epoch and canonical cut, checks all output capacities before applying business changes, and publishes an immutable frame to each outgoing edge. No waiting for a particular queue inside a stage. A frame with unchanged data is still emitted, so the frame also carries completion progress. The report sink drains while the producer feeds the journal. Workers are statically mapped into 1, 3 or 9 threads; the producer/sink is an additional thread. No global execution barrier; bounded channels eventually propagate backpressure. The same recorded journal is replayed under each mapping.

## Semantics

- Sources 1/2: trades, cancels, corrections; 3: complete prices; 4: USD conversion rates; 5: account/book mapping; 6: account gross limit. Source sequence starts at 1; the bounded reorder window holds later messages until a gap is filled. A duplicate source sequence is ignored. Canonical cut counts accepted events, not received events. Epoch boundaries and completeness are recorded in the in-memory journal.
- The gap flag is conservatively global. A gap is only detectable after a later sequence arrives; no heartbeat timeout is simulated. An incomplete report is diagnostic only, not an authoritative risk decision.
- FX Spot positions use signed base quantity and quote cash. MTM = (qty * mid + cash) * quote-to-USD; gross = abs(qty * mid * quote-to-USD). Currency exposure sums base and quote cash legs and converts each currency to USD. Gross uses net position per account/instrument; book and firm gross sum account gross. The limit is account gross utilization, not an order reservation. USD conversion inputs are independent of instrument marks. Mapping changes reaggregate positions under the new book.
- Trades are ordered and never conflated. Market/config updates are applied in canonical order; valuation is coalesced at epoch end. No guarantee of detecting intra-epoch limit breaches. Data availability is assumed after bootstrap; missing inputs fail the worker instead of silently using zero.

## Expected test

| Epoch | Canonical cut | Complete | Firm PnL USD | Firm gross USD |
|---|---:|---|---:|---:|
| 1 | 8 | yes | 10000 | 1110000 |
| 2 | 11 | no | 17000 | 784000 |
| 3 | 15 | yes | 16000 | 996000 |
| 4 | 15 | yes | 16000 | 996000 |

CTest checks values, ordering, gap quality, no-change progress, book migration, currency exposure and limit utilization across all three mappings. Assertions are active in Release. Worker errors fail the run; the timeout is a test watchdog, not a latency target.

## Deliberate limitations / next experiments

This is a correctness-first prototype, not production infrastructure or a benchmark. It uses epoch-wide full-map snapshots, `shared_ptr`, allocations, double arithmetic and ordered maps; not fixed-point, allocation-free, incremental contribution updates, or wait-free end-to-end. The runtime budget bounds epochs, not time or events inside an epoch. Epoch sizes, account counts and the in-memory journal are not bounded by the API. It does not implement partition sharding, CPU affinity, live source threads, source session restart, persistent WAL, snapshot recovery, per-key watermark, latest-view publication, or HA. Trade IDs must be globally unique and not reused, with corrections/cancels delivered once via source sequencing; no cross-source revision dedup or tombstones after cancellation. Corrections cannot change ownership. All inputs are trusted demo data; production validation, overflow/rounding policy, per-scope quality, and exception-safe transactional publication need separate design. The journal is prebuilt by the scenario, not an online durable sequencer. A production implementation should add incremental dirty-key propagation, bounded history/ACKs, source/session identity and stronger business revision semantics before performance tuning.
