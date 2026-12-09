#!/usr/bin/env python3
"""Standard-library reconciliation and statistics for project 3 CSV output."""

from __future__ import annotations

import argparse
import csv
import json
from collections import defaultdict
from pathlib import Path
from typing import Any


def read_csv(path: Path) -> list[dict[str, str]]:
    if not path.exists():
        return []
    with path.open(newline="", encoding="utf-8") as stream:
        return list(csv.DictReader(stream))


def fee_for(notional: int, quantity: int, config: dict[str, int]) -> int:
    fixed = quantity * config["fee_per_lot"]
    rate = config["fee_rate_numerator"]
    denominator = config["fee_rate_denominator"]
    if denominator <= 0:
        raise ValueError("fee_rate_denominator must be positive")
    return fixed + (notional * rate + denominator - 1) // denominator


def reconcile(trades: list[dict[str, str]], owner_id: int, config: dict[str, int]) -> dict[str, Any]:
    cash = config["initial_cash"]
    positions: dict[int, dict[str, int]] = defaultdict(lambda: {"quantity": 0, "basis": 0})
    realized = 0
    fees = 0
    seen: set[int] = set()

    for row in trades:
        trade_id = int(row["trade_id"])
        if trade_id in seen:
            raise ValueError(f"duplicate trade_id: {trade_id}")
        seen.add(trade_id)
        buy_owner = int(row["buy_owner_id"])
        sell_owner = int(row["sell_owner_id"])
        if owner_id not in (buy_owner, sell_owner):
            continue
        if owner_id == buy_owner == sell_owner:
            raise ValueError(f"self trade in account reconciliation: {trade_id}")
        side = 1 if owner_id == buy_owner else -1
        instrument_id = int(row["instrument_id"])
        price = int(row["price"])
        quantity = int(row["quantity"])
        numerator = (
            price
            * quantity
            * config["volume_multiple"]
            * config["amount_scale"]
        )
        if numerator % config["price_scale"] != 0:
            raise ValueError(f"inexact notional for trade {trade_id}")
        notional = numerator // config["price_scale"]
        fee = fee_for(notional, quantity, config)
        fees += fee
        cash += -side * notional - fee

        position = positions[instrument_id]
        old_quantity = position["quantity"]
        delta = side * quantity
        if old_quantity == 0 or old_quantity * delta > 0:
            position["basis"] += notional
            position["quantity"] += delta
            continue
        closing = min(abs(old_quantity), quantity)
        removed_basis = position["basis"] if closing == abs(old_quantity) else position["basis"] * closing // abs(old_quantity)
        position["basis"] -= removed_basis
        remaining = quantity - closing
        opening_notional = notional * remaining // quantity
        closing_notional = notional - opening_notional
        if old_quantity > 0:
            realized += closing_notional - removed_basis
        else:
            realized += removed_basis - closing_notional
        position["quantity"] = old_quantity + delta
        position["basis"] = opening_notional if remaining else position["basis"]

    return {
        "cash": cash,
        "realized_gross_pnl": realized,
        "fees": fees,
        "positions": {str(key): value for key, value in sorted(positions.items())},
    }


def analyze(input_dir: Path, config: dict[str, int], owner_id: int) -> dict[str, Any]:
    orders = read_csv(input_dir / "orders.csv")
    trades = read_csv(input_dir / "trades.csv")
    equity = read_csv(input_dir / "equity.csv")
    order_quantity = sum(int(row["quantity"]) for row in orders)
    filled = sum(int(row["filled_quantity"]) for row in orders)
    canceled = sum(int(row["canceled_quantity"]) for row in orders)
    by_price: dict[str, int] = defaultdict(int)
    active_volume = 0
    passive_volume = 0
    owner_order_sides = {
        int(row["order_id"]): int(row["side"])
        for row in orders
        if int(row["owner_id"]) == owner_id
    }
    for row in trades:
        quantity = int(row["quantity"])
        by_price[row["price"]] += quantity
        aggressor = int(row["aggressor_order_id"])
        passive = int(row["passive_order_id"])
        if aggressor in owner_order_sides:
            active_volume += quantity
        if passive in owner_order_sides:
            passive_volume += quantity

    equity_values = [int(row["equity"]) for row in equity]
    peak = None
    max_drawdown = 0
    for value in equity_values:
        peak = value if peak is None else max(peak, value)
        max_drawdown = max(max_drawdown, peak - value)

    reconciliation = reconcile(trades, owner_id, config)
    result: dict[str, Any] = {
        "orders": len(orders),
        "trades": len(trades),
        "fill_rate_ppm": filled * 1_000_000 // order_quantity if order_quantity else 0,
        "cancel_rate_ppm": canceled * 1_000_000 // order_quantity if order_quantity else 0,
        "active_volume": active_volume,
        "passive_volume": passive_volume,
        "volume_by_price": dict(sorted(by_price.items(), key=lambda item: int(item[0]))),
        "max_drawdown": max_drawdown,
        "reconciliation": reconciliation,
    }
    summary_path = input_dir / "summary.json"
    if summary_path.exists():
        with summary_path.open(encoding="utf-8") as stream:
            cpp_summary = json.load(stream)
        result["cpp_summary"] = cpp_summary
        comparisons = {}
        for key in ("cash", "fees", "realized_gross_pnl"):
            if key in cpp_summary:
                comparisons[key] = int(cpp_summary[key]) - reconciliation[key]
        result["reconciliation_difference"] = comparisons
        result["reconciled"] = bool(comparisons) and all(value == 0 for value in comparisons.values())
    return result


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--input-dir", type=Path, required=True)
    parser.add_argument("--output", type=Path)
    parser.add_argument("--owner-id", type=int, default=1)
    parser.add_argument("--initial-cash", type=int, default=0)
    parser.add_argument("--price-scale", type=int, default=10000)
    parser.add_argument("--amount-scale", type=int, default=100)
    parser.add_argument("--volume-multiple", type=int, default=1)
    parser.add_argument("--fee-per-lot", type=int, default=0)
    parser.add_argument("--fee-rate-numerator", type=int, default=0)
    parser.add_argument("--fee-rate-denominator", type=int, default=1000000)
    args = parser.parse_args()
    config = {
        key: getattr(args, key)
        for key in (
            "initial_cash",
            "price_scale",
            "amount_scale",
            "volume_multiple",
            "fee_per_lot",
            "fee_rate_numerator",
            "fee_rate_denominator",
        )
    }
    result = analyze(args.input_dir, config, args.owner_id)
    text = json.dumps(result, indent=2, sort_keys=True) + "\n"
    if args.output:
        args.output.write_text(text, encoding="utf-8")
    else:
        print(text, end="")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
