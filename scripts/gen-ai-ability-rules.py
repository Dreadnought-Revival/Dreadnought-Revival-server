#!/usr/bin/env python3
"""Which AI controller blueprints carry an ability fire rule for which module.

A bot only fires a module its controller has a rule for (AYNPCAIController
+0x860 m_fireAbilities, TArray<FYAIFireAbility>; matched by the tier-capped
ability class in 0x29C5F0). The battle-server mod copies a real rule from
another controller when a bot flies a player's module (see
battle-server-mod, "ability rules"); this table tells it where to find one.

Source: every cooked controller blueprint that defines m_fireAbilities itself,
and the ability blueprint names it imports. A module "family" is the ability
blueprint name without its tier suffix (AB_X_Ability_T2_BP -> AB_X_Ability_BP):
the game caps a rule's class to the bot's tier within that family (0x2FF860).
GUESS-free but approximate: an imported name is not proven to sit in the rule
array; the mod checks the loaded rules and skips a family it does not find.

"similar" maps a module family no controller has a rule for to the family whose
rule it borrows (GUESS, see below).

Usage: scripts/gen-ai-ability-rules.py <extracted DreadGame/Content> > data/ai/ability_rule_controllers.json
"""
import json, os, re, sys

def ability_family(name):
    """AB_X_Ability_T2_BP_C -> AB_X_Ability_BP; AB_X_Ability_T1_C -> AB_X_Ability.

    Only a trailing _C is the class suffix (Int_Cloak must stay); some
    abilities have no _BP (AB_DN_Int_Warp_Ability). Same rule as the mod's
    AbilityFamily and mmogbrain's botAbilityRuleSources."""
    if name.endswith('_C'):
        name = name[:-2]
    return re.sub(r'_T\d(?=(_BP)?$)', '', name)


root = sys.argv[1]
fam = {}
for dirpath, _, files in os.walk(os.path.join(root, 'Generic', 'AI')):
    for f in files:
        if not f.endswith('.uasset'):
            continue
        p = os.path.join(dirpath, f)
        b = open(p, 'rb').read()
        if b'm_fireAbilities' not in b:
            continue
        rel = os.path.relpath(p, root)[:-len('.uasset')].replace(os.sep, '/')
        name = rel.rsplit('/', 1)[-1]
        cls = '/Game/' + rel + '.' + name + '_C'
        for m in set(re.findall(rb'(AB_[A-Za-z0-9_]+)\x00', b)):
            family = ability_family(m.decode())
            fam.setdefault(family, set()).add(cls)

def rank(path):
    # Team Deathmatch and standard bots first: their rules were written for
    # the PvP ships; then training match, then PvE.
    for i, key in enumerate(('/TDM/', '/Standard/', '/TM/', '/AITypes/', '/PVE/')):
        if key in path:
            return (i, path)
    return (9, path)

rules = {k: sorted(v, key=rank)[:3] for k, v in sorted(fam.items())}

# Modules no controller has a rule for borrow the rule of the most similar one
# that has (GUESS, operator 2026-12-14: "extend the controller rules to be able
# to use the modules it currently can't use"). Names are
# AB_<class>_<slot>_<mechanism>_<effect>...: the mechanism (pulse, turret,
# mine, missile, buff, drone, cloak, catapult, fire mode, ...) must match;
# same class, slot and effect make a candidate better.
def parts(f):
    t = f.split('_')
    mech = re.sub(r'(?<=[a-z])[HLM]$', '', t[3]) if len(t) > 3 else ''
    mech = {'Tur': 'Turret', 'Movloak': 'Mov'}.get(mech, mech)
    return {'cls': t[1] if len(t) > 1 else '', 'slot': t[2] if len(t) > 2 else '', 'mech': mech,
            'eff': t[4] if len(t) > 4 and t[4] not in ('Ability', 'BP') else ''}

all_families = set()
for e in json.load(open(os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'data', 'assets',
                                     'ItemIDConversionTable.json')))['ItemIDLookUpTable']:
    obj = e['Asset'].split('.')[-1].replace('Default__', '')
    if obj.startswith('AB_'):
        all_families.add(ability_family(obj))
similar = {}
for f in sorted(all_families - set(rules)):
    pf, best = parts(f), None
    for g in rules:
        pg = parts(g)
        if not pf['mech'] or pf['mech'] != pg['mech']:
            continue
        score = 4 * (pf['cls'] == pg['cls']) + 4 * (pf['slot'] == pg['slot']) + 2 * (pf['eff'] == pg['eff'] != '')
        if best is None or (score, g) > best:
            best = (score, g)
    if best and best[0] >= 4:
        similar[f] = best[1]

json.dump({'rules': rules, 'similar': similar}, sys.stdout, indent=1, sort_keys=True)
sys.stdout.write('\n')
