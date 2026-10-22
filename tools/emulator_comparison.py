#!/usr/bin/env python3
"""Generate or check the individual-feature section of the emulator comparison."""
import argparse
import collections
import json
from pathlib import Path
import re
from urllib.parse import urlparse

from tools import feature_coverage as coverage

ROOT = Path(__file__).resolve().parents[1]
DATA = ROOT / 'docs/emulator-comparison-checklist.json'
DOCUMENT = ROOT / 'docs/emulator-comparison.md'
BEGIN = '<!-- individual-feature-matrix:start -->'
END = '<!-- individual-feature-matrix:end -->'
SYMBOLS = {'yes': '✓', 'no': '✗', 'partial': '◐', 'noop': '○', 'na': '—', 'unknown': '?'}
DESCRIPTION_LENGTH = (50, 220)
# A description explains the production Google Cloud Spanner feature in plain text. These
# patterns reject wording about the emulator, its sources or the repository, and anything
# that would break a Markdown table cell.
INTERNAL_WORDING = re.compile(
    r'emulat|\bfork|upstream|local\s*cloud|goccy|\bgit\b|\bbranch(?:es)?\b|\bevidence\b'
    r'|\btests?\b|\w+_test\b|(?-i:\b[A-Za-z]*[a-z]Test\b)|\btesting\b'
    r'|://|\bwww\.|\.(?:com|org|io|dev)\b'
    r'|\b(?!Node\.js\b)[\w-]+\.(?:cc|h|hpp|py|go|js|mjs|ts|json|ya?ml|md|proto|sql|sh|txt|csv|cfg|toml|bzl)\b',
    re.I)
MARKUP = re.compile(r'[`|<>\n\r\t]|\]\(|\*\*|^\s|\s$|\s{2}')
LABELS = {'yes': 'Implemented', 'no': 'Unavailable', 'partial': 'Partial',
          'noop': 'Accepted without the described effect', 'na': 'Not applicable',
          'unknown': 'Not established by this source review'}


def check_description(name, description):
    """Rejects a missing description or one that is not plain text about the production feature."""
    assert isinstance(description, str) and description.strip(), f'Missing description: {name}'
    low, high = DESCRIPTION_LENGTH
    assert low <= len(description) <= high, (
        f'Description for {name} must be {low}-{high} characters, not {len(description)}')
    assert description.endswith('.'), f'Description must end with a period: {name}'
    assert not MARKUP.search(description), f'Description must be plain text without | or markup: {name}'
    internal = INTERNAL_WORDING.search(description)
    assert not internal, f'Description has internal wording ({internal.group(0)!r}): {name}'
    assert description.lower().rstrip('.') != name.lower(), f'Description repeats the name: {name}'


def validate(data, inventory, root=ROOT):
    features = {f['id']: f for f in coverage.iter_features(inventory)}
    covered, names, descriptions = set(), set(), {}
    assert data['upstream_revision'] == 'a081a7e71aba5f4d05fc8c6b21ef1a269dcbac28'
    assert data['fork_revision'] == 'aa2520bfd2ae5bced1657505c288f9a985831a5a'
    assert data['baseline'] == 'production-google-cloud-spanner'
    excluded = data['excluded_checks']
    for group in data['groups']:
        ids = group['feature_ids']
        assert ids and set(ids) <= features.keys(), f'Unknown feature IDs: {ids}'
        covered.update(ids)
        assert group['upstream_source'] and group['checks'], ids
        for row in group['checks']:
            assert len(row) == 6, (f'Missing description or extra element (a check is [name, upstream, '
                                   f'extended, note, reference, description]): {row[0]}')
            name, upstream, extended, note, reference, description = row
            assert name and name not in names, f'Duplicate or empty check: {name}'
            names.add(name)
            check_description(name, description)
            other = descriptions.setdefault(description.lower(), name)
            assert other == name, f'Description reused by {other} and {name}: each check needs its own'
            assert upstream in SYMBOLS and extended in SYMBOLS, name
            assert note, f'Missing scope: {name}'
            if reference is None:
                assert excluded.get(name), f'Missing production reference or exclusion: {name}'
            else:
                parsed = urlparse(reference)
                assert (parsed.scheme == 'https' and
                        parsed.hostname in {'cloud.google.com', 'docs.cloud.google.com'} and
                        parsed.path.startswith('/spanner/') and
                        '/emulator' not in parsed.path), f'Not a production Spanner reference: {name}'
                assert name not in excluded, f'Excluded check has a production reference: {name}'
                assert 'na' not in {upstream, extended}, f'Production capability cannot be N/A: {name}'
        for fid in ids:
            for path in features[fid]['evidence'].get('implementation', []):
                assert (root / path).exists(), path
    assert covered == features.keys(), f'Missing inventory records: {features.keys() - covered}'
    assert set(excluded) <= names, 'Stale excluded checks'
    for entry in inventory['rpc_surface']:
        assert entry['rpc'] in names, f'Missing individual RPC: {entry["rpc"]}'
    source = (root / 'backend/query/feature_filter/gsql_supported_functions.cc').read_text()
    source = re.sub(r'//[^\n]*', '', source)
    public_functions = set(re.findall(r'"([a-z][a-z0-9_.]*)"', source))
    for name in public_functions:
        assert f'GoogleSQL {name.upper()}()' in names, f'Missing function: {name}'
    return features


def render(data, inventory, root=ROOT):
    features = validate(data, inventory, root)
    all_rows = [row for group in data['groups'] for row in group['checks']]
    rows = [row for row in all_rows if row[4] is not None]
    upstream = collections.Counter(row[1] for row in rows)
    extended = collections.Counter(row[2] for row in rows)
    lines = [BEGIN, '## Individual-feature scorecard', '',
        f'The scored baseline contains **{len(rows)} production-documented checks**. '
        'Each row describes the production feature in plain words and links to an '
        'official Google Cloud Spanner reference defining the feature, function or '
        'behavior; the two status columns describe emulator coverage of that '
        'production contract. Google\'s emulator source is evidence for its column, '
        'not the definition of the baseline.', '',
        f'All **{len(features)} canonical inventory records** and **{len(all_rows)} '
        'individual checks** remain accounted for. Local extensions and checks '
        'without a verified production counterpart appear in the '
        '[unscored appendix](#local-extensions-and-excluded-checks). '
        'The function list is the tracked subset, not a complete census of current '
        'production Spanner functions. Official reference pages and linked anchors '
        f'were checked on **{data["production_reference_reviewed"]}**.', '',
        'These are source-reviewed local capabilities at the pinned versions above, '
        'not benchmark results or a fresh test run. A check mark applies only to '
        'the behavior named in its row; consult the linked inventory notes for limits. '
        'Function rows cover the named function, not every overload, input or error. '
        'Test links are representative leads from the parent inventory record, '
        'not a claim that each individual row has a dedicated passing test. '
        'PostgreSQL examples and named options are expanded where tracked; this is '
        'not an exhaustive SQL grammar or PostgreSQL function census.', '',
        '| Symbol | Meaning |', '| --- | --- |']
    lines += [f'| {SYMBOLS[key]} | {label} |' for key, label in LABELS.items()]
    lines += ['', '### Checklist metrics', '',
              '| Production-contract coverage | Google emulator v1.5.58 | Extended emulator |', '| --- | ---: | ---: |']
    lines += [f'| {SYMBOLS[key]} {label} | {upstream[key]} | {extended[key]} |'
              for key, label in LABELS.items()]
    lines += [f'| **Production-documented checks** | **{len(rows)}** | **{len(rows)}** |', '',
              f'**{len(all_rows) - len(rows)} local or unmatched checks are excluded '
              'from these totals.** A production feature unavailable in an emulator '
              'is marked ✗, even when it is cloud-only. Counts are an unweighted '
              'inventory of the documented subset, not a production-parity percentage. '
              'A ✓ means implemented for the stated local development scope; it does '
              'not establish production durability, scale, performance or every '
              'documented variant.', '']
    categories = {c.get('id', c['name']): c['name'] for c in inventory['categories']}
    for category, heading in categories.items():
        groups = [g for g in data['groups']
                  if features[g['feature_ids'][0]]['category'] == category
                  and any(row[4] is not None for row in g['checks'])]
        if not groups:
            continue
        lines += [f'### {heading}', '',
                  '| Production feature / behavior | Description | Official Spanner reference | Google emulator v1.5.58 | Extended | Scope / difference | Emulator evidence |',
                  '| --- | --- | --- | :---: | :---: | --- | --- |']
        for group in groups:
            fid = group['feature_ids'][0]
            feature = features[fid]
            tests = feature['evidence'].get('tests', [])
            implementation = feature['evidence'].get('implementation', [])
            evidence = f'[inventory](feature-coverage.md) `{fid}`'
            if implementation:
                evidence += f' · [code](../{implementation[0]})'
            if tests:
                evidence += f' · [test](../{tests[0]})'
            for name, u, f, note, reference, description in group['checks']:
                if reference is None:
                    continue
                source = group['upstream_source']
                if name.startswith('GoogleSQL ') and name.endswith('()'):
                    source = 'backend/query/feature_filter/gsql_supported_functions.cc'
                    function_source = source
                    if name[10:-2] in {'TO_BASE32', 'FROM_BASE32', 'ZSTD_COMPRESS',
                                       'ZSTD_DECOMPRESS_TO_BYTES', 'ZSTD_DECOMPRESS_TO_STRING'}:
                        function_source = 'backend/query/spanner_string_functions.cc'
                    function_evidence = (f'[inventory](feature-coverage.md) `{fid}`'
                                         f' · [code](../{function_source})')
                    if tests:
                        function_evidence += f' · [test](../{tests[0]})'
                else:
                    function_evidence = evidence
                upstream_url = ('https://github.com/GoogleCloudPlatform/cloud-spanner-emulator/blob/'
                                + data['upstream_revision'] + '/' + source)
                lines.append('| ' + ' | '.join([
                    coverage.md_escape(name), coverage.md_escape(description),
                    f'[Google docs]({reference})', SYMBOLS[u], SYMBOLS[f],
                    coverage.md_escape(note), f'[upstream]({upstream_url}) · ' + function_evidence]) + ' |')
        lines.append('')
    lines += ['### Local extensions and excluded checks', '',
              'These rows do not define production feature coverage and do not enter '
              'the scorecard totals. An unmatched reference means the production '
              'counterpart was not established, not that Google Cloud lacks it.', '',
              '| Local or unmatched check | Description | Google emulator v1.5.58 | Extended | Reason excluded |',
              '| --- | --- | :---: | :---: | --- |']
    for name, u, f, note, reference, description in all_rows:
        if reference is None:
            lines.append('| ' + ' | '.join([coverage.md_escape(name), coverage.md_escape(description),
                         SYMBOLS[u], SYMBOLS[f],
                         coverage.md_escape(data['excluded_checks'][name])]) + ' |')
    lines.append('')
    lines += ['### Updating the checklist', '',
              'Edit `docs/emulator-comparison-checklist.json`, keeping the versioned '
              'evidence, production reference and each row\'s scope explicit. Each check '
              'is `[name, google_status, extended_status, scope, reference, description]`; '
              'the description is one or two plain-text sentences (50-220 characters, no '
              '`|`, markup or emulator wording) saying what the production feature does, '
              'takes or returns, and no two checks may share one. Use a '
              'verified official Spanner URL for every scored row; record an explicit '
              'exclusion for local-only or unmatched checks. Fork evidence and detailed limits '
              'remain in `docs/feature-coverage.yaml`. Then run:', '', '```shell',
              'python3 -m tools.emulator_comparison generate',
              'python3 -m tools.emulator_comparison check',
              'python3 -m unittest tools.emulator_comparison_test', '```', END]
    return '\n'.join(lines)


def update_document(document, section):
    assert document.count(BEGIN) == document.count(END) == 1, 'Expected one matrix block'
    start, end = document.index(BEGIN), document.index(END) + len(END)
    assert start < document.index(END), 'Reversed matrix markers'
    return document[:start] + section + document[end:]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('command', choices=['generate', 'check'])
    args = parser.parse_args()
    inventory = coverage.load_inventory(coverage.DEFAULT_INVENTORY)
    coverage.validate(inventory)
    data = json.loads(DATA.read_text())
    document = DOCUMENT.read_text()
    expected = update_document(document, render(data, inventory))
    if args.command == 'generate':
        DOCUMENT.write_text(expected)
        print(f'Wrote {DOCUMENT}')
    elif document != expected:
        raise SystemExit('Comparison matrix is stale; run python3 -m tools.emulator_comparison generate')
    else:
        print('Comparison matrix, totals, RPCs and function-name coverage are up to date.')


if __name__ == '__main__':
    main()
