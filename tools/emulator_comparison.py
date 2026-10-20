#!/usr/bin/env python3
"""Generate or check the individual-feature section of the emulator comparison."""
import argparse
import collections
import json
from pathlib import Path
import re

from tools import feature_coverage as coverage

ROOT = Path(__file__).resolve().parents[1]
DATA = ROOT / 'docs/emulator-comparison-checklist.json'
DOCUMENT = ROOT / 'docs/emulator-comparison.md'
BEGIN = '<!-- individual-feature-matrix:start -->'
END = '<!-- individual-feature-matrix:end -->'
SYMBOLS = {'yes': '✓', 'no': '✗', 'partial': '◐', 'noop': '○', 'na': '—', 'unknown': '?'}
LABELS = {'yes': 'Implemented', 'no': 'Unavailable', 'partial': 'Partial',
          'noop': 'Accepted without the described effect', 'na': 'Not applicable',
          'unknown': 'Not established by this source review'}


def validate(data, inventory, root=ROOT):
    features = {f['id']: f for f in coverage.iter_features(inventory)}
    covered, names = set(), set()
    assert data['upstream_revision'] == 'a081a7e71aba5f4d05fc8c6b21ef1a269dcbac28'
    assert data['fork_revision'] == 'aa2520bfd2ae5bced1657505c288f9a985831a5a'
    for group in data['groups']:
        ids = group['feature_ids']
        assert ids and set(ids) <= features.keys(), f'Unknown feature IDs: {ids}'
        covered.update(ids)
        assert group['upstream_source'] and group['checks'], ids
        for name, upstream, extended, note in group['checks']:
            assert name and name not in names, f'Duplicate or empty check: {name}'
            names.add(name)
            assert upstream in SYMBOLS and extended in SYMBOLS, name
            assert note, f'Missing scope: {name}'
        for fid in ids:
            for path in features[fid]['evidence'].get('implementation', []):
                assert (root / path).exists(), path
    assert covered == features.keys(), f'Missing inventory records: {features.keys() - covered}'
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
    rows = [row for group in data['groups'] for row in group['checks']]
    upstream = collections.Counter(row[1] for row in rows)
    extended = collections.Counter(row[2] for row in rows)
    added = sum(u in {'no', 'noop'} and f == 'yes' for _, u, f, _ in rows)
    expanded = sum(u == 'partial' and f == 'yes' for _, u, f, _ in rows)
    lines = [BEGIN, '## Individual-feature scorecard', '',
        f'This checklist contains **{len(rows)} individual checks**, covers all '
        f'**{len(features)} canonical inventory records**, and lists every registered '
        'RPC and every public name in the GoogleSQL allowlist separately. Bundled '
        'inventory records are expanded into operations, types, functions and '
        'behaviors. Headings only help navigation; each table row is counted separately.', '',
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
              '| Status | Google v1.5.58 | Extended |', '| --- | ---: | ---: |']
    lines += [f'| {SYMBOLS[key]} {label} | {upstream[key]} | {extended[key]} |'
              for key, label in LABELS.items()]
    lines += [f'| **Total individual checks** | **{len(rows)}** | **{len(rows)}** |', '',
              f'**{added} checks add implemented behavior** where the upstream baseline '
              f'is unavailable or has no effect; **{expanded} more expand partial '
              'behavior**. Counts describe this checklist only. They are not a '
              'production-parity percentage, and splitting a feature into more rows '
              'does not make it more important. Shared features are counted in both columns.', '']
    categories = {c.get('id', c['name']): c['name'] for c in inventory['categories']}
    for category, heading in categories.items():
        groups = [g for g in data['groups']
                  if features[g['feature_ids'][0]]['category'] == category]
        if not groups:
            continue
        lines += [f'### {heading}', '',
                  '| Individual feature / behavior | Google v1.5.58 | Extended | Scope / difference | Evidence |',
                  '| --- | :---: | :---: | --- | --- |']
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
            for name, u, f, note in group['checks']:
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
                    coverage.md_escape(name), SYMBOLS[u], SYMBOLS[f],
                    coverage.md_escape(note), f'[upstream]({upstream_url}) · ' + function_evidence]) + ' |')
        lines.append('')
    lines += ['### Updating the checklist', '',
              'Edit `docs/emulator-comparison-checklist.json`, keeping the versioned '
              'evidence and each row\'s scope explicit. Fork evidence and detailed limits '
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
