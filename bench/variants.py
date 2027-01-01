# SPDX-License-Identifier: GPL-2.0-only
"""Generate the matched policy changes under build/ without rewriting src/."""
from pathlib import Path
from subprocess import run

root = Path(__file__).resolve().parents[1]
build = root / 'build'
source = root / 'src/policy.bpf.c'
policy = source.read_text()
changes = {
    'no_serial': ('unsigned options = votes->serial & votes->eligible;', 'unsigned options = 0;'),
    'no_retain': ('    if (!options) options = votes->retain & votes->team & votes->eligible;', ''),
    'no_pref': ('    if (!options) options = votes->preferred & votes->eligible;', ''),
    'no_borrow': ('if (mean >= d->slice && can_borrow', 'if (0 && mean >= d->slice && can_borrow'),
    'no_predict': ('if (!h || h > BASE) h = BASE;', 'h = 0;'),
    'no_local': ('take_thread(best, cpu, keep ? previous : ~0ULL, margin, grace)',
                 'take_thread(best, cpu, keep ? previous : ~0ULL, 0, 0)'),
}


def replace(text, before, after):
    if text.count(before) != 1:
        raise ValueError(f'Expected one occurrence of {before!r}')
    return text.replace(before, after)


for name, args in changes.items():
    target = build / name
    target.mkdir(parents=True, exist_ok=True)
    (target / 'policy.bpf.c').write_text(replace(policy, *args))

# Change the accounting fraction only. Keep placement, slices and lending caps.
target = build / 'proportional'
target.mkdir(exist_ok=True)
header = replace((root / 'src/fair.h').read_text(),
                 'm->units = shares * (m->total < cpus ? m->total : cpus);', 'm->units = m->total;')
header = replace(header, 'total * m->d[job % MAX_JOB].units / m->units',
                 'total * m->d[job % MAX_JOB].width / m->units')
(target / 'fair.h').write_text(header)
(target / 'policy.bpf.c').write_text(policy)

# Original comparison policy without the two added protection rules.
target = build / 'baseline'
target.mkdir(exist_ok=True)
with (root / 'bench/protection.patch').open() as patch:
    run(['patch', '-R', '-s', '-o', target / 'policy.bpf.c', source], stdin=patch, check=True)
