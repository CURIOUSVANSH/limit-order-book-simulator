#!/usr/bin/env python3
"""Run the LOB engine and summarize/plot its CSV execution report."""

from __future__ import annotations

import argparse
import csv
import html
import json
import math
import re
import statistics
import subprocess
import sys
from pathlib import Path
from typing import Any


def percentile(values: list[float], percentile_value: float) -> float | None:
    if not values:
        return None
    ordered = sorted(values)
    position = (len(ordered) - 1) * percentile_value
    lower = math.floor(position)
    upper = math.ceil(position)
    if lower == upper:
        return ordered[lower]
    return ordered[lower] * (upper - position) + ordered[upper] * (position - lower)


def read_report(path: Path) -> list[dict[str, str]]:
    with path.open("r", newline="", encoding="utf-8-sig") as source:
        reader = csv.DictReader(source)
        required = {
            "event",
            "timestamp_ns",
            "best_bid",
            "best_ask",
            "bid_quantity",
            "ask_quantity",
            "spread",
            "imbalance",
            "reference_mid",
            "trade_price",
            "trade_quantity",
            "latency_ns",
        }
        missing = required.difference(reader.fieldnames or [])
        if missing:
            raise ValueError(f"{path} is missing report columns: {', '.join(sorted(missing))}")
        return list(reader)


def number(row: dict[str, str], field: str) -> float | None:
    value = (row.get(field) or "").strip()
    if not value:
        return None
    return float(value)


def _summarize_rows(rows: list[dict[str, str]]) -> dict[str, Any]:
    snapshots = [row for row in rows if row["event"] != "FILL"]
    fills = [row for row in rows if row["event"] == "FILL"]
    # The engine records processing time on command rows, not on individual fills.
    latencies = [
        value
        for row in snapshots
        if (value := number(row, "latency_ns")) is not None
    ]

    signed_slippage: list[tuple[float, float, float]] = []
    for row in fills:
        price = number(row, "trade_price")
        quantity = number(row, "trade_quantity")
        reference_mid = number(row, "reference_mid")
        if price is None or quantity is None or reference_mid is None or reference_mid <= 0:
            continue
        direction = 1.0 if row.get("side", "").upper() == "BUY" else -1.0
        signed_slippage.append(
            (direction * (price - reference_mid), quantity, reference_mid)
        )

    fill_quantity = sum(quantity for _, quantity, _ in signed_slippage)
    weighted_slippage = (
        sum(value * quantity for value, quantity, _ in signed_slippage) / fill_quantity
        if fill_quantity
        else None
    )
    weighted_reference_mid = (
        sum(mid * quantity for _, quantity, mid in signed_slippage) / fill_quantity
        if fill_quantity
        else None
    )
    slippage_bps = (
        weighted_slippage / weighted_reference_mid * 10_000
        if weighted_slippage is not None and weighted_reference_mid
        else None
    )

    spread_points = [
        (int(row["timestamp_ns"]), float(row["spread"]))
        for row in snapshots
        if row.get("spread", "").strip()
    ]
    imbalance_points = [
        (int(row["timestamp_ns"]), float(row["imbalance"]))
        for row in snapshots
        if row.get("imbalance", "").strip()
    ]
    full_depth_report = bool(
        snapshots and "total_bid_quantity" in snapshots[0]
    )
    top_imbalance_values = [
        value
        for row in snapshots
        if (value := number(row, "top_imbalance")) is not None
    ]
    if not full_depth_report and not top_imbalance_values:
        top_imbalance_values = [value for _, value in imbalance_points]
    total_bid_values = [
        value
        for row in snapshots
        if (value := number(row, "total_bid_quantity")) is not None
    ]
    total_ask_values = [
        value
        for row in snapshots
        if (value := number(row, "total_ask_quantity")) is not None
    ]
    measured_processing_ns = sum(latencies)

    return {
        "commands": len(snapshots),
        "throughput_orders_per_second": (
            len(latencies) * 1_000_000_000 / measured_processing_ns
            if measured_processing_ns
            else None
        ),
        "fills": len(fills),
        "filled_quantity": sum(
            int(row["trade_quantity"])
            for row in fills
            if row.get("trade_quantity", "").strip()
        ),
        "spread_observations": len(spread_points),
        "average_spread": (
            statistics.mean(value for _, value in spread_points) if spread_points else None
        ),
        "imbalance_observations": len(imbalance_points),
        "imbalance_scope": "full_depth" if full_depth_report else "top_of_book_legacy",
        "average_imbalance": (
            statistics.mean(value for _, value in imbalance_points)
            if imbalance_points
            else None
        ),
        "average_top_of_book_imbalance": (
            statistics.mean(top_imbalance_values) if top_imbalance_values else None
        ),
        "average_total_bid_quantity": (
            statistics.mean(total_bid_values) if total_bid_values else None
        ),
        "average_total_ask_quantity": (
            statistics.mean(total_ask_values) if total_ask_values else None
        ),
        "slippage_price_units": weighted_slippage,
        "slippage_bps": slippage_bps,
        "latency_ns": {
            "samples": len(latencies),
            "p50": percentile(latencies, 0.50),
            "p95": percentile(latencies, 0.95),
            "p99": percentile(latencies, 0.99),
            "max": max(latencies) if latencies else None,
        },
        "_spread_points": spread_points,
        "_latencies": latencies,
    }


def summarize(rows: list[dict[str, str]]) -> dict[str, Any]:
    grouped: dict[str, list[dict[str, str]]] = {}
    for row in rows:
        symbol = (row.get("symbol") or "DEFAULT").strip() or "DEFAULT"
        grouped.setdefault(symbol, []).append(row)

    per_symbol = {
        symbol: _summarize_rows(symbol_rows)
        for symbol, symbol_rows in grouped.items()
    }
    summary = _summarize_rows(rows)
    summary["by_symbol"] = {
        symbol: {
            key: value
            for key, value in metrics.items()
            if not key.startswith("_")
        }
        for symbol, metrics in per_symbol.items()
    }
    summary["_spread_points_by_symbol"] = {
        symbol: metrics["_spread_points"]
        for symbol, metrics in per_symbol.items()
    }

    if len(per_symbol) > 1:
        summary["filled_quantity"] = None
        summary["average_spread"] = None
        summary["average_imbalance"] = None
        summary["average_top_of_book_imbalance"] = None
        summary["average_total_bid_quantity"] = None
        summary["average_total_ask_quantity"] = None
        summary["slippage_price_units"] = None
        summary["slippage_bps"] = None
        summary["imbalance_scope"] = "per_symbol; cross-symbol averages omitted"
        summary["spread_observations"] = sum(
            metrics["spread_observations"] for metrics in per_symbol.values()
        )
        summary["imbalance_observations"] = sum(
            metrics["imbalance_observations"] for metrics in per_symbol.values()
        )
    return summary


def plot_results(summary: dict[str, Any], output_dir: Path) -> None:
    output_dir.mkdir(parents=True, exist_ok=True)
    for symbol, spread_points in summary["_spread_points_by_symbol"].items():
        if not spread_points:
            continue
        safe_symbol = re.sub(r"[^A-Za-z0-9._-]+", "_", symbol)
        filename = (
            "spread.svg"
            if len(summary["_spread_points_by_symbol"]) == 1 and symbol == "DEFAULT"
            else f"spread_{safe_symbol}.svg"
        )
        _write_spread_svg(
            spread_points,
            output_dir / filename,
            f"Bid-ask spread over time: {symbol}",
        )

    latencies = summary["_latencies"]
    if latencies:
        _write_latency_svg(latencies, output_dir / "latency_histogram.svg")


def _svg_text(x: float, y: float, text: str, *, anchor: str = "middle",
              size: int = 12, rotate: int | None = None) -> str:
    transform = f' transform="rotate({rotate} {x:.1f} {y:.1f})"' if rotate else ""
    return (
        f'<text x="{x:.1f}" y="{y:.1f}" text-anchor="{anchor}" '
        f'font-family="sans-serif" font-size="{size}"{transform}>'
        f'{html.escape(text)}</text>'
    )


def _svg_header(title: str) -> list[str]:
    return [
        '<svg xmlns="http://www.w3.org/2000/svg" width="900" height="500" '
        'viewBox="0 0 900 500">',
        '<rect width="100%" height="100%" fill="white"/>',
        _svg_text(450, 30, title, size=18),
    ]


def _write_spread_svg(points: list[tuple[int, float]], path: Path,
                      title: str = "Bid-ask spread over time") -> None:
    points = sorted(points, key=lambda point: point[0])
    left, right, top, bottom = 85.0, 875.0, 55.0, 420.0
    timestamps = [timestamp for timestamp, _ in points]
    spreads = [spread for _, spread in points]
    time_min, time_max = min(timestamps), max(timestamps)
    spread_min, spread_max = min(spreads), max(spreads)
    if time_min == time_max:
        time_max = time_min + 1
    if spread_min == spread_max:
        spread_min -= 0.5
        spread_max += 0.5
    else:
        padding = (spread_max - spread_min) * 0.05
        spread_min -= padding
        spread_max += padding

    def x_position(timestamp: int) -> float:
        return left + (timestamp - time_min) / (time_max - time_min) * (right - left)

    def y_position(spread: float) -> float:
        return bottom - (spread - spread_min) / (spread_max - spread_min) * (
            bottom - top
        )

    parts = _svg_header(title)
    for index in range(5):
        fraction = index / 4
        y = top + fraction * (bottom - top)
        value = spread_max - fraction * (spread_max - spread_min)
        parts.append(f'<line x1="{left}" y1="{y:.1f}" x2="{right}" y2="{y:.1f}" '
                     'stroke="#dddddd"/>')
        parts.append(_svg_text(left - 8, y + 4, f"{value:.4g}", anchor="end"))
        timestamp = time_min + fraction * (time_max - time_min)
        parts.append(_svg_text(left + fraction * (right - left), bottom + 22,
                               f"{(timestamp - time_min) / 1_000_000:.4g}"))
    coordinates = " ".join(
        f"{x_position(timestamp):.1f},{y_position(spread):.1f}"
        for timestamp, spread in points
    )
    parts.extend([
        f'<polyline points="{coordinates}" fill="none" stroke="#1769aa" '
        'stroke-width="2"/>',
        f'<line x1="{left}" y1="{top}" x2="{left}" y2="{bottom}" stroke="black"/>',
        f'<line x1="{left}" y1="{bottom}" x2="{right}" y2="{bottom}" stroke="black"/>',
        _svg_text(450, 480, "Elapsed time (ms)"),
        _svg_text(22, 240, "Bid-ask spread (price units)", rotate=-90),
        "</svg>",
    ])
    path.write_text("\n".join(parts), encoding="utf-8")


def _write_latency_svg(latencies: list[float], path: Path) -> None:
    left, right, top, bottom = 85.0, 875.0, 55.0, 420.0
    bin_count = min(50, max(10, int(math.sqrt(len(latencies)))))
    minimum, maximum = min(latencies), max(latencies)
    if minimum == maximum:
        minimum -= 0.5
        maximum += 0.5
    counts = [0] * bin_count
    for latency in latencies:
        index = int((latency - minimum) / (maximum - minimum) * bin_count)
        counts[min(index, bin_count - 1)] += 1
    highest_count = max(counts)
    parts = _svg_header("Order-processing latency")
    for index in range(5):
        fraction = index / 4
        y = bottom - fraction * (bottom - top)
        value = highest_count * fraction
        parts.append(f'<line x1="{left}" y1="{y:.1f}" x2="{right}" y2="{y:.1f}" '
                     'stroke="#dddddd"/>')
        parts.append(_svg_text(left - 8, y + 4, f"{value:.4g}", anchor="end"))
    bin_width = (right - left) / bin_count
    for index, count in enumerate(counts):
        height = count / highest_count * (bottom - top)
        x = left + index * bin_width
        y = bottom - height
        parts.append(f'<rect x="{x + 1:.1f}" y="{y:.1f}" '
                     f'width="{max(0, bin_width - 2):.1f}" height="{height:.1f}" '
                     'fill="#1769aa"/>')
    parts.extend([
        f'<line x1="{left}" y1="{top}" x2="{left}" y2="{bottom}" stroke="black"/>',
        f'<line x1="{left}" y1="{bottom}" x2="{right}" y2="{bottom}" stroke="black"/>',
        _svg_text(left, bottom + 22, f"{minimum:.4g}", anchor="start"),
        _svg_text(right, bottom + 22, f"{maximum:.4g}", anchor="end"),
        _svg_text(450, 480, "Engine processing latency (ns)"),
        _svg_text(22, 240, "Command count", rotate=-90),
        "</svg>",
    ])
    path.write_text("\n".join(parts), encoding="utf-8")


def run_engine(
    engine: Path, orders: Path, report: Path, engine_options: list[str]
) -> None:
    engine = engine.resolve()
    orders = orders.resolve()
    try:
        with orders.open("rb") as source:
            completed = subprocess.run(
                [str(engine), *engine_options],
                stdin=source,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                check=False,
            )
    except OSError as error:
        raise RuntimeError(f"could not run engine {engine}: {error}") from error
    if completed.returncode != 0:
        detail = completed.stderr.decode("utf-8", errors="replace").strip()
        raise RuntimeError(f"engine exited with status {completed.returncode}: {detail}")
    report.parent.mkdir(parents=True, exist_ok=True)
    report.write_bytes(completed.stdout)


def main() -> int:
    parser = argparse.ArgumentParser(
        description=(
            "Run LOB.cpp on an order CSV and analyze its fill/book report. "
            "Input prices support up to four decimal places; append owner_id "
            "and symbol columns for ownership rules and multiple books. "
            "Engine tick-size, risk, and snapshot options can be forwarded."
        )
    )
    parser.add_argument("--input", type=Path, help="existing C++ engine report CSV")
    parser.add_argument("--orders", type=Path, help="input order-stream CSV")
    parser.add_argument("--engine", type=Path, help="compiled LOB executable")
    parser.add_argument("--report", type=Path, help="where to save engine output")
    parser.add_argument(
        "--tick-size",
        action="append",
        default=[],
        metavar="SYMBOL=PRICE",
        help="set a symbol's minimum tick; may be repeated",
    )
    parser.add_argument(
        "--max-order-quantity", type=int, help="optional per-order quantity cap"
    )
    parser.add_argument(
        "--max-order-notional", help="optional per-order notional cap"
    )
    parser.add_argument("--snapshot-in", type=Path, help="restore a saved book")
    parser.add_argument("--snapshot-out", type=Path, help="save the final resting book")
    parser.add_argument("--output-dir", type=Path, default=Path("lob_analytics"))
    parser.add_argument("--no-plots", action="store_true", help="skip chart generation")
    args = parser.parse_args()

    try:
        engine_options: list[str] = []
        engine_options.extend(
            option for tick_size in args.tick_size for option in ("--tick-size", tick_size)
        )
        if args.max_order_quantity is not None:
            engine_options.extend(
                ["--max-order-quantity", str(args.max_order_quantity)]
            )
        if args.max_order_notional is not None:
            engine_options.extend(
                ["--max-order-notional", args.max_order_notional]
            )
        if args.snapshot_in:
            engine_options.extend(["--snapshot-in", str(args.snapshot_in.resolve())])
        if args.snapshot_out:
            engine_options.extend(["--snapshot-out", str(args.snapshot_out.resolve())])

        if args.orders:
            if not args.engine:
                parser.error("--orders requires --engine")
            report_path = args.report or (args.output_dir / "engine_report.csv")
            run_engine(args.engine, args.orders, report_path, engine_options)
        elif args.input:
            if args.engine or args.report or engine_options:
                parser.error("engine and runtime options are only used with --orders")
            report_path = args.input
        else:
            parser.error("provide either --input REPORT.csv or --orders ORDERS.csv --engine PATH")

        summary = summarize(read_report(report_path))
        if not args.no_plots:
            plot_results(summary, args.output_dir)
        summary.pop("_spread_points")
        summary.pop("_latencies")
        summary.pop("_spread_points_by_symbol")
        print(json.dumps(summary, indent=2, allow_nan=False))
        if not args.no_plots:
            print(f"SVG plots written to: {args.output_dir.resolve()}", file=sys.stderr)
        return 0
    except (OSError, ValueError, RuntimeError, csv.Error) as error:
        print(f"LOB analytics error: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())