# Limit Order Book Simulator

![Python](https://img.shields.io/badge/Python-3776AB?style=for-the-badge&logo=python&logoColor=white)
![GitHub](https://img.shields.io/badge/Open_Source-181717?style=for-the-badge&logo=github&logoColor=white)
![C++](https://img.shields.io/badge/C++-20%2B-00599C?style=flat-square&logo=cplusplus&logoColor=white)

A small, deterministic limit order book simulator. The matching engine is written in C++; a Python tool runs it, summarizes its report, and creates SVG charts.

> **Scope:** This is an educational and portfolio project. It is not connected to an exchange and must not be used to place live orders.

## What it demonstrates

- **Price-time priority:** The best price trades first; orders at the same price are filled FIFO. Trades execute at the resting order's price.
- **Four order actions:** `LIMIT`, `MARKET`, `CANCEL`, and `MODIFY`. A size reduction at the same price keeps priority; a price change or size increase loses it.
- **Separate books by symbol:** Bids and asks for each symbol are isolated from one another.
- **Exact prices:** Prices use integer ticks at four-decimal precision instead of floating-point comparisons. Per-symbol tick sizes can be configured.
- **Basic safeguards:** Optional owner checks, self-trade prevention, and per-order quantity and notional limits.
- **Snapshots:** Save and restore resting orders in price-time order.
- **Analytics:** Per-symbol spread and imbalance summaries, slippage when a reference mid-price is available, processing throughput and latency percentiles.

## How it works

The C++ engine keeps bid levels in descending price order and ask levels in ascending order. Each price level has a FIFO queue. A hash index maps active order IDs to their book locations, which makes it quick to find an order for cancellation or modification. Price-level operations still use ordered maps.

The engine reads a CSV order stream from standard input and writes a CSV report to standard output. The Python script can launch the engine, save that report, calculate metrics, and draw charts. It uses the Python standard library; the charts are SVG files.

## Build, test, and run

You need a C++17 compiler and Python 3. In PowerShell, from the project folder, run:

```powershell
$env:PATH = "C:\msys64\ucrt64\bin;$env:PATH"
g++ -std=c++17 -O2 -Wall -Wextra -Wpedantic .\LOB.cpp -o .\lob.exe
.\lob.exe --self-test
py -3 .\LOB.py --orders .\orders.csv --engine .\lob.exe
```

The first line assumes MSYS2 UCRT64 is installed at `C:\msys64`; change or omit it if your compiler is installed elsewhere or already on `PATH`.

The test command runs 22 built-in deterministic and stress tests. The sample-run command writes `lob_analytics\engine_report.csv`, prints a JSON summary, and creates SVG charts. To analyze an existing report instead, use:

```powershell
py -3 .\LOB.py --input .\lob_analytics\engine_report.csv
```

The C++ executable also has a small local benchmark:

```powershell
.\lob.exe --benchmark 5000
```

## Sample session and expected result

[`orders.csv`](orders.csv) contains a fictional ACME and BETA session with synthetic timestamps spaced 1 ms apart. It exercises resting quotes, crossing and market orders, partial fills, modifies, cancels, an empty-book market order, and rejected ghost and wrong-owner cancels.

The run should contain **28 commands**, **11 fill rows totaling 34 units in ACME**, and **3 safely rejected cancels**. BETA has resting quotes but no trades. The report includes a separate row for each fill, so fill rows are additional to the command-result rows. The Python summary keeps symbol-level metrics separate rather than combining prices from different books.

## CSV format

The first six input columns are required; owner and symbol are optional:

```csv
timestamp_ns,type,order_id,side,price,quantity,owner_id,symbol
```

Prices accept up to four decimal places. A market order uses `0` for its price. Owner IDs enable ownership checks and self-trade prevention, but they are supplied by the CSV and are not authenticated identities. Orders without a symbol use `DEFAULT`.

Useful engine options can also be passed through Python:

```powershell
py -3 .\LOB.py --orders .\orders.csv --engine .\lob.exe --tick-size ACME=0.01 --max-order-quantity 100 --max-order-notional 1000
```

Run `.\lob.exe --help` and `py -3 .\LOB.py --help` for the full option lists.

## Metrics and benchmark caveats

The latency timer surrounds only the C++ order-processing call. It excludes CSV parsing, report output, Python, networking, and exchange time. The sample is useful for checking behavior, but too small to make reliable performance claims.

The built-in benchmark compares the engine with a simple vector-queue implementation on 5,000 inserts followed by 5,000 cancellations. In three local runs, the median measured speedup was about **11.05x**. This workload has one price level per side and does not include matching, CSV I/O, or network activity; it is not an exchange-performance result. Details and raw measurements are in [`ENGINEERING_LOG.md`](ENGINEERING_LOG.md).

## Limitations and what production would require

| Current limitation | Why it matters | What a production system would need |
|---|---|---|
| Single-threaded, in-memory book | It is deterministic and simple to reason about, but one process has limited capacity and loses state on a crash. | Keep one ordered writer per book or shard; add measured capacity planning, durable logging, recovery, and tested failover. |
| CSV input/output only | The engine has no live order-entry or market-data connection. | Authenticated exchange/user gateways, sequence handling, reconnect logic, feed-gap recovery, and reconciliation with the venue. |
| Per-order caps; owner IDs are unverified | These checks do not control total account exposure, and an owner string is not proof of identity. | Authenticated identities plus account- and portfolio-level position, notional, loss, credit, and order-rate limits with exposure reservation. |
| Snapshot is not a crash-safe journal | It stores the resting book at the end of a run; it cannot by itself reconstruct every event or guarantee recovery after interruption. | Durable, sequenced event log; atomic snapshots; replay; recovery and failover tests. |
| Simplified venue rules and operations | Real venues differ in order types, time-in-force, auctions, halts, fees, and self-trade behavior. The project also lacks operational controls. | Implement and test the target venue's exact rules; add audit trails, monitoring, alerts, a kill switch, security review, and compliance sign-off. |
| Narrow synthetic benchmark | Insert/cancel timings do not predict performance under real traffic or matching-heavy load. | Replay representative traffic and measure end-to-end tail latency, throughput, contention, and recovery under load. |

These are deliberate scope boundaries for a simulator, not claims that it is ready to handle real money. See [`ENGINEERING_LOG.md`](ENGINEERING_LOG.md) for implementation details, test notes, and remaining caveats.

👨‍💻 Author
Vansh Panchal

High-school student exploring programming, technology, economics, and interdisciplinary problem-solving.

Always learning. Always experimenting.

Built as an independent learning project.
