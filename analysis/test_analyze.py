import json
import tempfile
import unittest
from pathlib import Path

from analyze import analyze, reconcile


class AnalyzeTest(unittest.TestCase):
    def setUp(self):
        self.config = {
            "initial_cash": 1000000,
            "price_scale": 10000,
            "amount_scale": 100,
            "volume_multiple": 10,
            "fee_per_lot": 2,
            "fee_rate_numerator": 1,
            "fee_rate_denominator": 1000000,
        }
        self.trades = [
            {"trade_id": "1", "buy_owner_id": "1", "sell_owner_id": "2", "instrument_id": "1", "price": "1000", "quantity": "4"},
            {"trade_id": "2", "buy_owner_id": "3", "sell_owner_id": "1", "instrument_id": "1", "price": "1100", "quantity": "2"},
        ]

    def test_reconcile_open_close_and_fees(self):
        result = reconcile(self.trades, 1, self.config)
        self.assertEqual(result["positions"]["1"]["quantity"], 2)
        self.assertEqual(result["positions"]["1"]["basis"], 200)
        self.assertEqual(result["realized_gross_pnl"], 20)
        self.assertEqual(result["fees"], 14)
        self.assertEqual(result["cash"], 999806)

    def test_statistics_and_cpp_comparison(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            (root / "orders.csv").write_text(
                "order_id,owner_id,side,quantity,filled_quantity,canceled_quantity\n"
                "1,1,1,4,4,0\n2,2,2,4,4,0\n3,1,2,2,2,0\n4,3,1,2,2,0\n",
                encoding="utf-8",
            )
            (root / "trades.csv").write_text(
                "trade_id,buy_owner_id,sell_owner_id,instrument_id,price,quantity,aggressor_order_id,passive_order_id\n"
                + "\n".join(f"{row['trade_id']},{row['buy_owner_id']},{row['sell_owner_id']},{row['instrument_id']},{row['price']},{row['quantity']},{2 if index == 0 else 3},{1 if index == 0 else 4}" for index, row in enumerate(self.trades))
                + "\n",
                encoding="utf-8",
            )
            (root / "equity.csv").write_text("equity\n100\n110\n105\n", encoding="utf-8")
            expected = reconcile(self.trades, 1, self.config)
            (root / "summary.json").write_text(json.dumps({key: expected[key] for key in ("cash", "fees", "realized_gross_pnl")}), encoding="utf-8")
            result = analyze(root, self.config, 1)
            self.assertTrue(result["reconciled"])
            self.assertEqual(result["active_volume"], 2)
            self.assertEqual(result["passive_volume"], 4)
            self.assertEqual(result["max_drawdown"], 5)


if __name__ == "__main__":
    unittest.main()
