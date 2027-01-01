# SPDX-License-Identifier: GPL-2.0-only
"""Recalculate the published metrics with just the Python standard library."""
import csv
from collections import Counter, defaultdict
from math import isclose
from pathlib import Path
from statistics import mean, median

DATA = Path(__file__).resolve().parents[1] / 'data'


def read(name):
    with (DATA / (name + '.tsv')).open(encoding='utf-8') as f:
        yield from csv.DictReader(f, delimiter='\t')


def key(row):
    return tuple(row[k] for k in ('experiment', 'order', 'work', 'round', 'policy'))


def verify_runs():
    jobs = defaultdict(list)
    for row in read('jobs'):
        jobs[key(row)].append(row)
    counts = Counter()
    for row in read('runs'):
        batch = jobs.pop(key(row))
        assert [j['job'] for j in batch] == list('1234')
        wall = [float(j['wall_ms']) for j in batch]
        cpu = [float(j['user_ms']) + float(j['sys_ms']) for j in batch]
        counts[row['experiment']] += 1
        def total(field):
            return sum(float(j[field]) for j in batch)
        def check(field, actual):
            assert isclose(float(row[field]), actual, abs_tol=1e-8), (key(row), field)
        check('batch_ms', max(wall))
        check('avg_ms', mean(wall))
        check('migrations', total('migrations'))
        check('switches', total('voluntary') + total('involuntary'))
        check('cpu_ms', sum(cpu))
        check('util_pct', 100 * sum(cpu) / (8 * max(wall)))
        if row['loans']:
            check('loans', total('loans'))
        if row['p99_ms']:
            check('p99_ms', max(float(j['p99_ms']) for j in batch if j['p99_ms']))
        if row['work'] == 'wide':
            check('eps', total('eps'))
            check('skew_pp', max(abs(100 * c / sum(cpu) - 25) for c in cpu))
        if row['work'] == 'mix':
            check('solo_ms', wall[0])
    assert not jobs and counts == {'external': 80, 'ablation': 192, 'locality': 36}
    print('Verified 308 runs against 1,232 job records.')


def compare(samples, work, variant, reference, field='batch_ms'):
    def group(mode):
        return {r['round']: float(r[field]) for r in samples
                if r['work'] == work and r['policy'] == mode}
    a, b = group(variant), group(reference)
    assert a and a.keys() == b.keys()
    changes = [100 * (a[k] / b[k] - 1) for k in a]
    print(f'{work:6} {field:11} {variant} vs {reference}: '
          f'{median(a.values()):.2f} vs {median(b.values()):.2f}, '
          f'{median(changes):+.2f}% paired, lower in {sum(x < 0 for x in changes)}/{len(a)}')


def credit_experiments():
    """Check the new batch summaries separately from the first release."""
    groups = defaultdict(list)
    seen = set()
    for r in read('credit'):
        key = (r['series'], r['case'], r['mode'], r['round'])
        assert key not in seen
        seen.add(key)
        cores = int(r['case'].split(':')[0])
        assert isclose(float(r['batch']), max(float(r['first']), float(r['other'])))
        assert isclose(float(r['util']), 100 * float(r['cpu_ms']) / (cores * float(r['batch'])))
        if r['series'] == 'fundevent':
            assert isclose(float(r['loss']), float(r['a_start']) - float(r['a_end']), abs_tol=1e-8)
            assert 0 < float(r['phase_ms']) <= float(r['batch'])
            assert all(0 <= float(r[k]) <= 100 for k in ('missing_pct', 'none_pct'))
        groups[r['series']].append(dict(r, policy=r['mode'], work=r['case']))
    assert {s: len(rows) for s, rows in groups.items()} == {
        'cashtrace': 72, 'fundcheck': 96, 'fundevent': 48, 'fundrepeat': 125,
        'fundwide': 64, 'fundtail': 64, 'fundstress': 40,
    }
    print('Credit experiment: 389 timed runs and 120 diagnostic runs.')
    for suite, rows in groups.items():
        if suite == 'cashtrace':
            continue
        print(suite)
        for work in sorted({r['work'] for r in rows}):
            if suite == 'fundevent':
                for f in ('missing_pct', 'none_pct', 'a_end'):
                    summary = {p: round(median(float(r[f]) for r in rows
                                               if r['work'] == work and r['mode'] == p), 3)
                               for p in ('full', 'capacity', 'floor', 'combo')}
                    print(work, f, summary)
            elif suite in ('fundwide', 'fundtail'):
                for f in ('eps', 'p99', 'skew_pp'):
                    compare(rows, work, 'combo', 'full', f)
            else:
                for ref in sorted({r['mode'] for r in rows} - {'combo'}):
                    compare(rows, work, 'combo', ref, 'batch')
                if work.split(':')[1] != '0':
                    compare(rows, work, 'combo', 'full', 'p99')
        if suite == 'fundcheck':
            compare(rows, '8:2:4:4:4', 'floor', 'full', 'p99')
            compare(rows, '8:2:4:4:4', 'capacity', 'full', 'p99')


def main():
    credit_experiments()
    print("\nPrevious release (e6f9bbd)")
    verify_runs()
    records = defaultdict(list)
    for row in read('runs'):
        records[row['experiment']].append(row)
    for ref in ('fair', 'nativecg'):
        for metric in ('batch_ms', 'solo_ms'):
            compare(records['external'], 'mix', 'full', ref, metric)
        for metric in ('eps', 'p99_ms', 'migrations'):
            compare(records['external'], 'wide', 'full', ref, metric)
    for work in ('mix', 'cg4'):
        for ref in ('proportional', 'no_predict', 'no_pref', 'no_serial', 'no_retain', 'baseline'):
            compare(records['ablation'], work, 'full', ref)
        compare(records['ablation'], work, 'no_retain', 'no_borrow')
    compare(records['ablation'], 'wide', 'full', 'no_pref', 'migrations')
    compare(records['locality'], 'wide', 'full', 'no_local', 'migrations')
    print('\nEssay: independent six-round series and dispatch samples')
    paired = list(read('paired'))
    assert len(paired) == 108
    for w in sorted({r['work'] for r in paired}):
        compare(paired, w, 'full', 'baseline')
    compare(paired, 'six', 'full', 'baseline', 'p99_ms')
    counts = Counter()
    blocked = Counter()
    for r in read('dispatch'):
        assert [int(r[f'w{i}']) for i in range(4)] == [0, 6533333, 6533333, 6533333]
        counts[r['policy']] += 1
        if int(r['team']) == 0 and all(int(r[f'b{i}']) >= int(r[f'w{i}']) for i in (1, 2, 3)):
            blocked[r['policy']] += 1
    for mode in ('baseline', 'full'):
        print(f'{mode}: {blocked[mode]}/{counts[mode]} dispatch samples with all three groups '
              'at or above their caps and no completion candidate')
    assert counts == {'baseline': 6214, 'full': 6130} and blocked == {'baseline': 5325}


if __name__ == '__main__':
    main()
