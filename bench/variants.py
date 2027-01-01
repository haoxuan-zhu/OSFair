# SPDX-License-Identifier: GPL-2.0-only
"""Generate the matched policy changes under build/ without rewriting src/."""
from hashlib import sha256
from pathlib import Path
from subprocess import run

root = Path(__file__).resolve().parents[1]
build = root / 'build'
source = root / 'src/policy.bpf.c'


# Reverse each change independently to keep the archived controls reproducible.
def undo(change, src, name):
    dest = build / name / 'policy.bpf.c'
    dest.parent.mkdir(parents=True, exist_ok=True)
    with (root / 'bench' / (change + '.patch')).open() as patch:
        run(['patch', '-R', '-s', '-o', dest, src], stdin=patch, check=True)
    return dest


capacity = undo('common', source, 'capacity')
undo('capacity', source, 'floor')
previous = undo('capacity', capacity, 'previous')
undo('protection', previous, 'baseline')
policy = previous.read_text()
if sha256(policy.encode()).hexdigest() != '8276fe40c0181c3f47dd0df466d705a7a0277c1e5b03aab46122efa0f8f67c58':
    raise ValueError("Reconstructed policy differs from e6f9bbd")

# The original eight-way comparison starts from that same policy.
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
