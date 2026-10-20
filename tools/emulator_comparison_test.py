"""Checks that the comparison cannot silently omit features or miscount them."""
import copy
import json
import unittest

from tools import emulator_comparison as comparison
from tools import feature_coverage as coverage


class ComparisonTest(unittest.TestCase):
    def setUp(self):
        self.inventory = coverage.load_inventory(coverage.DEFAULT_INVENTORY)
        self.data = json.loads(comparison.DATA.read_text())

    def test_real_checklist_covers_inventory_rpcs_and_public_functions(self):
        comparison.validate(self.data, self.inventory)

    def test_missing_feature_record_is_rejected(self):
        self.data['groups'].pop()
        with self.assertRaisesRegex(AssertionError, 'Missing inventory'):
            comparison.validate(self.data, self.inventory)

    def test_duplicate_named_check_is_rejected(self):
        group = self.data['groups'][0]
        group['checks'].append(copy.deepcopy(group['checks'][0]))
        with self.assertRaisesRegex(AssertionError, 'Duplicate'):
            comparison.validate(self.data, self.inventory)

    def test_missing_rpc_is_rejected(self):
        group = self.data['groups'][0]
        group['checks'][0][0] = 'Renamed RPC'
        with self.assertRaisesRegex(AssertionError, 'Missing individual RPC'):
            comparison.validate(self.data, self.inventory)

    def test_missing_public_function_is_rejected(self):
        for group in self.data['groups']:
            for row in group['checks']:
                if row[0] == 'GoogleSQL ABS()':
                    row[0] = 'Renamed function'
        with self.assertRaisesRegex(AssertionError, 'Missing function: abs'):
            comparison.validate(self.data, self.inventory)

    def test_invalid_status_is_rejected(self):
        self.data['groups'][0]['checks'][0][1] = 'probably'
        with self.assertRaises(AssertionError):
            comparison.validate(self.data, self.inventory)

    def test_missing_namespaced_function_is_rejected(self):
        for group in self.data['groups']:
            for row in group['checks']:
                if row[0] == 'GoogleSQL NET.HOST()':
                    row[0] = 'Renamed network function'
        with self.assertRaisesRegex(AssertionError, 'Missing function: net.host'):
            comparison.validate(self.data, self.inventory)

    def test_totals_change_with_the_checklist(self):
        rows = [r for g in self.data['groups'] for r in g['checks']]
        text = comparison.render(self.data, self.inventory)
        self.assertIn(f'**{len(rows)} individual checks**', text)
        for state, symbol in comparison.SYMBOLS.items():
            left = sum(r[1] == state for r in rows)
            right = sum(r[2] == state for r in rows)
            self.assertIn(f'| {symbol} {comparison.LABELS[state]} | {left} | {right} |', text)
        self.data['groups'][0]['checks'].append(
            ['Added test behavior', 'no', 'yes', 'Fixture only.'])
        self.assertIn(f'**{len(rows) + 1} individual checks**',
                      comparison.render(self.data, self.inventory))

    def test_generation_preserves_handwritten_sections_and_rejects_bad_markers(self):
        original = 'intro\n' + comparison.BEGIN + '\nstale\n' + comparison.END + '\nfooter'
        block = comparison.BEGIN + '\nnew table\n' + comparison.END
        self.assertEqual('intro\n' + block + '\nfooter',
                         comparison.update_document(original, block))
        for broken in ['no markers', original + comparison.BEGIN,
                       comparison.END + comparison.BEGIN]:
            with self.subTest(document=broken), self.assertRaises(AssertionError):
                comparison.update_document(broken, block)


if __name__ == '__main__':
    unittest.main()
