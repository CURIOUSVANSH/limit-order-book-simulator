# Engineering Notes

## How the book works

Prices are accepted with up to four decimal places and stored as signed 64-bit integer ticks (`1 tick = 0.0001` price units). This keeps price comparisons exact. Values with excess precision or outside the supported range are rejected.

Bids are kept in descending price order and asks in ascending order. Each price level has a FIFO `std::list` of orders. An `unordered_map` points from each active order ID to its level and list iterator, so the engine can find an order quickly when it is canceled or modified. Looking up an ID and removing it from its queue are average O(1); navigating price levels uses ordered maps.

Incoming limit and market orders match at the resting order's price. A limit order's unfilled remainder rests on the book; an unfilled market remainder is discarded. If an incoming order reaches a resting order with the same non-empty owner ID, the engine rejects the remaining quantity rather than skipping that maker. Any external fills made earlier in that same command remain executed.

Modifying an order downward at the same price keeps its queue position. Changing its price or increasing its size loses priority. A rejected modification leaves the existing order in place. Owned orders can only be canceled or modified with the matching owner ID. This is an ownership check only: the engine does not authenticate owner IDs.

## Symbols, risk limits, and snapshots

Each symbol has its own book. Older six-column input uses the `DEFAULT` symbol. The optional `--tick-size SYMBOL=PRICE` setting checks prices against that symbol's tick; symbols without a setting use 0.0001.

The optional `--max-order-quantity N` and `--max-order-notional PRICE` settings are disabled unless supplied. Quantity limits apply to an individual order. Limit-order notional is checked at its limit price; market-order notional is checked against the opposing depth currently available to execute. These controls do not enforce account-wide exposure.

`--snapshot-out FILE` saves resting limit orders in price-time order. `--snapshot-in FILE` restores them before processing new input and rejects invalid, duplicate, or crossing orders. A snapshot preserves the resting book, but it is not a transactional event log or a crash-safe database. Restore with the same tick-size and risk configuration used when saving.

## Input and report formats

Order input uses this header:

```csv
timestamp_ns,type,order_id,side,price,quantity[,owner_id[,symbol]]
```

The original six-column format still works. `owner_id` and `symbol` are optional and must be appended in that order. A blank or missing symbol means `DEFAULT`; self-trade prevention is inactive for blank owner IDs. Prices such as `42`, `42.5`, and `42.5001` are accepted; `42.50001` is rejected.

The report contains one command-result row per input order and a `FILL` row for each trade. Prices in the report are rendered as decimal values. Book snapshots include best-level and full-book quantities, full-depth imbalance, and top-of-book imbalance. Full-depth imbalance is `(total_bid_quantity - total_ask_quantity) / (total_bid_quantity + total_ask_quantity)`, or zero when the book is empty.

The Python tool reads both current full-depth reports and the earlier top-of-book report format. It groups metrics and spread charts by symbol rather than averaging prices from different instruments. It can launch the C++ engine and pass through repeated `--tick-size SYMBOL=PRICE` options, risk limits, and snapshot paths.

## Benchmark

Run `lob.exe --benchmark 5000` to compare the engine with a deliberately simple baseline. Both process 5,000 alternating-side limit inserts followed by the same deterministic, shuffled cancellation sequence. The baseline uses vector queues and scans them to find IDs; the engine uses FIFO lists and an order-ID hash index.

Measurements were taken on Windows with MSYS2 UCRT64 GCC 16.2.0, using `-std=c++17 -O2 -Wall -Wextra -Wpedantic`. Input generation happens outside the timed sections. Three runs of 10,000 operations produced:

| Run | Optimized elapsed | Optimized ops/s | Naive elapsed | Naive ops/s | Speedup |
|---:|---:|---:|---:|---:|---:|
| 1 | 7.3904 ms | 1,353,107 | 81.6297 ms | 122,504 | 11.05x |
| 2 | 7.1417 ms | 1,400,227 | 78.6229 ms | 127,189 | 11.01x |
| 3 | 11.2250 ms | 890,869 | 162.5653 ms | 61,514 | 14.48x |

The median speedup in these runs was 11.05x. These are local results for an insert/cancel workload with one price level per side. They exclude CSV parsing and report output, and do not represent exchange-grade latency. Repeat the benchmark on the target machine with a representative workload before drawing performance conclusions.

## Checks and known limitations

- Built with C++17 and `-O2 -Wall -Wextra -Wpedantic`; compilation completed without warnings.
- `lob.exe --self-test` passed 22 built-in tests, including a 20,000-order same-price queue, risk-cap checks, and integer-boundary cases.
- CLI checks covered separate symbols, per-symbol tick sizes, owner checks, and snapshot restart with FIFO order preserved.
- A 25,000-command stress run processed 10,000 same-price bids, 5,000 owner-checked cancels, and 5,000 crossing sells from a different owner. The report contained all 5,000 expected cancels and fills.
- Additional CLI stress, risk, snapshot, and analytics checks are recorded here: 8,334 cancellations and 16,666 FIFO fills in the earlier stress run; off-tick, over-quantity, and over-notional orders rejected without changing the book; and two-symbol snapshot restore preserved owner IDs, prices, and FIFO order.
- Boundary checks covered maximum signed 64-bit quantities, price-level overflow, four-decimal precision, and exact aggregate fill quantities in Python.
- Analytics checks covered current and legacy CSV reports, per-symbol summaries and spread charts, imbalance metrics, and p50/p95/p99 latency reporting.
- Address/undefined-behavior sanitizer testing could not run because the installed GCC distribution does not include the sanitizer runtime libraries.

The engine is single-threaded and has no exchange network adapter, authenticated identity integration, account-wide risk ledger, or venue-specific protocol. Its latency measurement surrounds only the C++ order-processing call; it excludes CSV parsing, report writing, and network time.
