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
             'https://docs.cloud.google.com/spanner/docs/transactions',
             'Groups several reads and writes so that they commit together or not at all.'])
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
        row = ['Local test helper', 'no', 'yes', 'Fixture only.', None,
               'Stands in for a helper that exists only around a database, not in the service.']
        self.data['groups'][0]['checks'].append(row)
        self.data['excluded_checks'][row[0]] = 'Local tooling only.'
        after = comparison.render(self.data, self.inventory)
        start, end = '### Checklist metrics', '### Data API and sessions'
        before_metrics = before.split(start)[1].split(end)[0].split('**')[0]
        after_metrics = after.split(start)[1].split(end)[0].split('**')[0]
        self.assertEqual(before_metrics, after_metrics)
        self.assertIn('| Local test helper | Stands in for a helper that exists only around a database, '
                      'not in the service. | ✗ | ✓ | Local tooling only. |', after)

    def test_every_check_has_a_description(self):
        rows = [r for g in self.data['groups'] for r in g['checks']]
        self.assertTrue(all(len(r) == 6 and r[5] for r in rows))
        self.assertEqual(len({r[5].lower() for r in rows}), len(rows))

    def test_check_without_a_description_is_rejected(self):
        row = self.data['groups'][0]['checks'][0]
        row.pop()
        with self.assertRaisesRegex(AssertionError, 'Missing description'):
            comparison.validate(self.data, self.inventory)
        for blank in ['', '   ', None]:
            with self.subTest(description=blank):
                row.append(blank)
                with self.assertRaisesRegex(AssertionError, 'Missing description'):
                    comparison.validate(self.data, self.inventory)
                row.pop()

    def test_description_must_be_plain_text_about_the_production_feature(self):
        bad = {
            'pipe': 'Joins two strings with the concatenation operator | and returns the result.',
            'backticks': 'Returns the `STRUCT` that holds every column of the row the query matched.',
            'markup': 'Returns the <b>number</b> of rows that a query would read from its table.',
            'link': 'Reads rows by key, as described in [the guide](docs/guide) of the service.',
            'url': 'Reads rows by key, as described at https://cloud.google.com/spanner/docs.',
            'emulator': 'Reads rows by key from a database, as the emulator does for local work.',
            'fork': 'Reads rows by key from a database, with the fork adding more behavior.',
            'upstream': 'Reads rows by key from a database, the same way as in the upstream code.',
            'localcloud': 'Reads rows by key from a database, as LocalCloud does for developers.',
            'test name': 'Reads rows by key from a database, and is covered by ReadRowsTest cases.',
            'test word': 'Reads rows by key from a database, and has a test for each key kind.',
            'file name': 'Reads rows by key from a database, and is implemented in reads.cc here.',
            'short': 'Reads one row.',
            'long': 'Reads rows by key from a database. ' * 8,
            'no period': 'Reads rows by key from a database and returns them in key order',
        }
        for label, text in bad.items():
            with self.subTest(label=label):
                self.data['groups'][0]['checks'][0][5] = text
                with self.assertRaisesRegex(AssertionError, 'escription'):
                    comparison.validate(self.data, self.inventory)

    def test_description_cannot_repeat_the_name_or_another_description(self):
        group = self.data['groups'][0]
        group['checks'][0][5] = group['checks'][0][0]
        with self.assertRaisesRegex(AssertionError, 'escription'):
            comparison.validate(self.data, self.inventory)
        self.data = json.loads(comparison.DATA.read_text())
        rows = [r for g in self.data['groups'] for r in g['checks']]
        rows[1][5] = rows[0][5].upper()
        with self.assertRaisesRegex(AssertionError, 'Description reused'):
            comparison.validate(self.data, self.inventory)

    def test_description_column_follows_the_name_column_in_every_table(self):
        text = comparison.render(self.data, self.inventory)
        headers = [line for line in text.splitlines()
                   if line.startswith('| ') and '---' not in line and '| Symbol |' not in line
                   and ('feature / behavior' in line or 'Local or unmatched' in line)]
        self.assertGreater(len(headers), 5)
        for header in headers:
            self.assertEqual('Description', [c.strip() for c in header.strip('|').split('|')][1], header)
        rows = [r for g in self.data['groups'] for r in g['checks']]
        for row in rows:
            self.assertIn(f'| {row[5]} |', text)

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
