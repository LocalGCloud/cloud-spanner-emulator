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
        production_rows = [r for r in rows if r[4] is not None]
        text = comparison.render(self.data, self.inventory)
        self.assertIn(f'**{len(rows)} individual checks**', text)
        for state, symbol in comparison.SYMBOLS.items():
            left = sum(r[1] == state for r in production_rows)
            right = sum(r[2] == state for r in production_rows)
            self.assertIn(f'| {symbol} {comparison.LABELS[state]} | {left} | {right} |', text)
        self.data['groups'][0]['checks'].append(
            ['Added test behavior', 'no', 'yes', 'Fixture only.',
             'https://docs.cloud.google.com/spanner/docs/transactions'])
        self.assertIn(f'**{len(rows) + 1} individual checks**',
                      comparison.render(self.data, self.inventory))

    def test_scored_rows_require_official_production_references(self):
        for url in ['https://github.com/GoogleCloudPlatform/cloud-spanner-emulator',
                    'https://docs.cloud.google.com/bigquery/docs/reference/standard-sql/functions-all',
                    'https://docs.cloud.google.com/spanner/docs/emulator',
                    'http://cloud.google.com/spanner/docs/transactions']:
            with self.subTest(url=url):
                self.data['groups'][0]['checks'][0][4] = url
                with self.assertRaisesRegex(AssertionError, 'Not a production Spanner reference'):
                    comparison.validate(self.data, self.inventory)

    def test_missing_reference_requires_an_explicit_exclusion(self):
        self.data['groups'][0]['checks'][0][4] = None
        with self.assertRaisesRegex(AssertionError, 'Missing production reference or exclusion'):
            comparison.validate(self.data, self.inventory)

    def test_production_capabilities_cannot_be_hidden_as_not_applicable(self):
        self.data['groups'][0]['checks'][0][1] = 'na'
        with self.assertRaisesRegex(AssertionError, 'Production capability cannot be N/A'):
            comparison.validate(self.data, self.inventory)

    def test_local_extensions_are_excluded_from_production_metrics(self):
        before = comparison.render(self.data, self.inventory)
        row = ['Local test helper', 'no', 'yes', 'Fixture only.', None]
        self.data['groups'][0]['checks'].append(row)
        self.data['excluded_checks'][row[0]] = 'Local tooling only.'
        after = comparison.render(self.data, self.inventory)
        start, end = '### Checklist metrics', '### Data API and sessions'
        before_metrics = before.split(start)[1].split(end)[0].split('**')[0]
        after_metrics = after.split(start)[1].split(end)[0].split('**')[0]
        self.assertEqual(before_metrics, after_metrics)
        self.assertIn('| Local test helper | ✗ | ✓ | Local tooling only. |', after)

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
