#!/usr/bin/env python3
"""Import the final (2022) scoring table into data/scoring/ScoringTable.json.

Input: the operator's export of the live game's last scoring config
(2026-12-18): {"ScoringTable": [66 rows], "ScoringParamsTable": [1 object]}.
It replaces the 1.11.1/1.12.0 datamine (scripts/gen-scoring-table.py): 56 of
the 66 rows have other values, one row is new (PODTDMPodPickedUp, Id 74 --
the event mmogbrain had GUESSED values for as PODTDMPickup), and it carries
the fields the old sheets lacked: per-row AssignXPToAllShips, Apply*Mlt,
ApplyTierBonus, RewardCategory, NotifyDuringMatch, and the ScoringParamsTable
(per-event XP multipliers, free XP split, fleet free XP and credit
multipliers, credit buckets, score cap).

Each row keeps the EYScoringEventID name mmogbrain sends ("Enum"), taken from
the current file by EventName; NameForPlayer's NSLOCTEXT(...) is reduced to
its display text (mmogbrain wraps it in its own).

Usage: scripts/import-scoring-2022.py <export.json>
"""
import json, os, re, sys

here = os.path.dirname(os.path.abspath(__file__))
dst = os.path.join(here, '..', 'data', 'scoring', 'ScoringTable.json')
src = json.load(open(sys.argv[1]))
old = {r['EventName']: r for r in json.load(open(dst))['rows']}
enum_by_id = {74: 'PODTDMPickup'}  # EYScoringEventID ordinal 74 (scoring_events.go)

rows = []
for r in src['ScoringTable']:
    o = old.get(r['EventName'])
    enum = o['Enum'] if o else enum_by_id.get(r['Id'])
    if not enum:
        sys.exit(f"no EYScoringEventID for {r['EventName']} (Id {r['Id']})")
    m = re.match(r'NSLOCTEXT\("[^"]*",\s*"[^"]*",\s*"(.*)"\)$', r.get('NameForPlayer', ''))
    row = dict(r)
    row['Enum'] = enum
    # A value string must name every mode the row lists: the client logs
    # ParseRewardForEvent and skips the REST of the row otherwise
    # (TestEveryScoringValueNamesEveryRowMode). The export has one such gap,
    # BERSERKER's EventXP without TER; spelled out as 0 (what the mode got).
    modes = [m.strip() for m in r.get('GameModes', '').split(':') if m.strip()]
    for k in ('EventScore', 'EventXP', 'EventCredits', 'RibbonScore', 'RibbonXP', 'RibbonCredits'):
        v = r.get(k) or ''
        have = set(re.findall(r'([A-Za-z_]+)\s*\(', v))
        if have:
            for mode in modes:
                if mode not in have:
                    v += f' : {mode}(0)'
                    print(f"padded {r['EventName']} {k} with {mode}(0)")
            row[k] = v
    row['NameForPlayer'] = m.group(1) if m else r.get('NameForPlayer', '')
    for k in ('RibbonName', 'RibbonDesc'):
        m = re.match(r'NSLOCTEXT\("[^"]*",\s*"[^"]*",\s*"(.*)"\)$', row.get(k, '') or '')
        if m:
            row[k] = m.group(1)
    rows.append(row)

out = {
    'source': 'Live game final scoring config (operator export 2026-12-18, "ScoringTable_final_2022"); '
              'replaces the 1.11.1/1.12.0 datamine',
    'rows': rows,
    'params': src['ScoringParamsTable'][0],
}
json.dump(out, open(dst, 'w'), indent=1)
print(f"{len(rows)} rows, params {sorted(out['params'])}")
