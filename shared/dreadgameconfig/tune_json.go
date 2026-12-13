package dreadgameconfig

import (
	"bytes"
	"cmp"
	"encoding/json"
	"os"
	"path/filepath"
	"regexp"
	"slices"
	"sort"
	"strconv"
	"strings"
	"sync"
)

// sortedMapKeys returns a map's keys in a stable order.
//
// Every builder below used to walk its map directly, so the emitted JSON came
// out in a different order on every process start. That is not cosmetic: the
// tables ship compressed in YA_TuneReturn, so the payload SIZE moved run to run
// (measured 17851 / 17894 / 17988 for identical data), which no size tripwire
// can pin and which makes a real regression indistinguishable from noise.
func sortedMapKeys[K cmp.Ordered, V any](m map[K]V) []K {
	keys := make([]K, 0, len(m))
	for k := range m {
		keys = append(keys, k)
	}
	slices.Sort(keys)
	return keys
}

var (
	tuneJSONOnce                   sync.Once
	weaponsTuneJSON                string
	projectilesTuneJSON            string
	abilitiesTuneJSON              string
	officersTuneJSON               string
	featsTuneJSON                  string
	gameModifiersTuneJSON          string
	battleReadyTuneJSON            string
	killScoringTuneJSON            string
	waveScoringTuneJSON            string
	defendScoringTuneJSON          string
	remainingPlayerScoringTuneJSON string
	medalScoringTuneJSON           string
)

// otsTableRowsJSON echoes a cooked OTS data table back to the client verbatim:
// every row, every field, under the row's OWN name.
//
// This replaced a builder that reshaped the table into something the client
// could not use. Measured against a live client 2026-08-15, on every weapon of
// every pawn:
//
//	LogYTuneManager:Error: LoadWeaponRow() Weapon Data for
//	  'WP_CreepPrimary01_weapon01_BP' Couldn't be found.
//
// The client looks rows up by BLUEPRINT ASSET NAME, which is exactly the key
// DN_Weapons_OTS_DT.json already uses. The old builder was wrong three ways at
// once, and each one alone would have caused that error:
//
//  1. RowName was synthesised as "Weapon_<itemID>", matching nothing.
//  2. It walked AllWeapons(), which is keyed by player item id, so of the
//     table's 226 rows only 159 survived -- creep weapons and turret abilities
//     have no item id and vanished entirely.
//  3. It copied 11 of the row's 47 fields.
//
// Echoing the file needs none of that to be got right, and cannot drift from
// the client's expectations, because it IS the client's table.
func otsTableRowsJSON(fileName string) string {
	data, err := os.ReadFile(DataTablePath(fileName))
	if err != nil {
		return `[]`
	}
	var table struct {
		Rows map[string]map[string]any `json:"rows"`
	}
	// Numbers as written in the cooked table (json.Number), not float64: a
	// decimal field whose value is whole ("1000.0", "1.0") must stay "1000.0".
	// Through float64 it came back as "1000", and the balancing editor, which
	// tells integer fields from decimal ones by the original value
	// (mmogbrain tune_editor.go), refused 1.5 for a 1.0 damage multiplier --
	// 2,164 weapon and 11,960 projectile values (2026-12-11). The client reads
	// every tune value as text with its own int or double accessor, so
	// "1000.0" and "1000" read the same there.
	dec := json.NewDecoder(bytes.NewReader(data))
	dec.UseNumber()
	if err := dec.Decode(&table); err != nil {
		return `[]`
	}
	rows := make([]map[string]any, 0, len(table.Rows))
	for _, name := range sortedMapKeys(table.Rows) {
		row := exportedTuneRow(table.Rows[name])
		// "Name" is the key the client indexes rows by: its tune rebuild
		// (0x3D2130) reads each row's "Name" into the lookup maps that
		// LoadWeaponRow and the projectile/officer lookups search (verified in
		// the exe 2026-11-07). "RowName" matched nothing.
		row["Name"] = name
		rows = append(rows, row)
	}
	out, err := json.Marshal(rows)
	if err != nil {
		return `[]`
	}
	return string(out)
}

// exportedTuneRow writes one row the way the game's own export writes it.
// The client's backup load (YTuneManager::LoadBackupDataTablesFromAssets,
// 0x3C83D0) fills every tune slot from UDataTable::GetTableAsJSON; a battle
// server logged that JSON on 2026-12-11 (smoke host, mod hook on
// GetTableAsJSON 0x18F69C0). Our extracted tables differ from it in two ways:
//
//   - enums carry their type: "EYContextActionType::YCAT_None" where the
//     export has "YCAT_None" (m_contextActionType in every ability table,
//     m_affectedTeam in DN_GameModifiers_DT);
//   - fixed-size lists are flattened: "m_cooldownWin", "m_cooldownWin[1]", ...
//     where the export has "m_cooldownWin": [0, -1, 0.1, 0]
//     (DN_BattleReadyUpdate_DT).
//
// Everything else (numbers, bools, texts) is the same value.
func exportedTuneRow(src map[string]any) map[string]any {
	row := make(map[string]any, len(src)+1)
	lists := map[string][]any{}
	for field, value := range src {
		if m := tuneListElement.FindStringSubmatch(field); m != nil {
			i, _ := strconv.Atoi(m[2])
			l := lists[m[1]]
			for len(l) <= i {
				l = append(l, nil)
			}
			l[i] = exportedTuneValue(value)
			lists[m[1]] = l
			continue
		}
		row[field] = exportedTuneValue(value)
	}
	for field, l := range lists {
		// Element 0 is the plain field.
		l[0] = row[field]
		row[field] = l
	}
	return row
}

var (
	tuneListElement = regexp.MustCompile(`^(.+)\[(\d+)\]$`)
	tuneEnumValue   = regexp.MustCompile(`^E[A-Za-z0-9_]+::([A-Za-z0-9_]+)$`)
)

func exportedTuneValue(v any) any {
	if s, ok := v.(string); ok {
		if m := tuneEnumValue.FindStringSubmatch(s); m != nil {
			return m[1]
		}
	}
	return v
}

// otsTableSetJSON is a tune slot the client fills from a whole folder of
// tables: one child per table, named after the table, each the table's rows
// (LoadBackupDataTablesFromAssets 0x3C83D0, read 2026-12-11). AbilitiesTune
// is every table in /Game/Generic/DataTables/Abilities/ under its asset name
// ("DN_AbilityPulse_OTS_DT"); FeatsTune every table in .../ShipFeats/ under
// its name with "_OTS_DT" removed ("DN_Feats_AssaultHeavy"). Up to then this
// server sent both as one flat array of a few fields per row, which the client
// would have put in place of its own abilities and feats.
func otsTableSetJSON(dir string, key func(table string) string) string {
	files, _ := filepath.Glob(filepath.Join(DataTablePath(dir), "*.json"))
	sort.Strings(files)
	set := map[string]json.RawMessage{}
	for _, f := range files {
		table := strings.TrimSuffix(filepath.Base(f), ".json")
		set[key(table)] = json.RawMessage(otsTableRowsJSON(filepath.Join(dir, filepath.Base(f))))
	}
	out, err := json.Marshal(set)
	if err != nil {
		return `{}`
	}
	return string(out)
}

func buildTuneJSONCache() {
	weaponsTuneJSON = otsTableRowsJSON("DN_Weapons_OTS_DT.json")
	projectilesTuneJSON = buildProjectilesTuneJSON()
	abilitiesTuneJSON = otsTableSetJSON("Abilities", func(t string) string { return t })
	officersTuneJSON = otsTableRowsJSON("DN_Officers_OTS_DT.json")
	featsTuneJSON = otsTableSetJSON("ShipFeats", func(t string) string { return strings.ReplaceAll(t, "_OTS_DT", "") })
	gameModifiersTuneJSON = otsTableRowsJSON("Progression/GameModifiers/DN_GameModifiers_DT.json")
	battleReadyTuneJSON = otsTableRowsJSON("DN_BattleReadyUpdate_DT.json")
	killScoringTuneJSON = buildKillScoringTuneJSON()
	waveScoringTuneJSON = buildWaveScoringTuneJSON()
	defendScoringTuneJSON = buildDefendScoringTuneJSON()
	remainingPlayerScoringTuneJSON = buildRemainingPlayerScoringTuneJSON()
	medalScoringTuneJSON = buildMedalScoringTuneJSON()
}

func ensureTuneJSONCache() {
	tuneJSONOnce.Do(buildTuneJSONCache)
}

func WeaponsTuneJSON() string {
	ensureTuneJSONCache()
	return weaponsTuneJSON
}

func ProjectilesTuneJSON() string {
	ensureTuneJSONCache()
	return projectilesTuneJSON
}

func AbilitiesTuneJSON() string {
	ensureTuneJSONCache()
	return abilitiesTuneJSON
}

func OfficersTuneJSON() string {
	ensureTuneJSONCache()
	return officersTuneJSON
}

func FeatsTuneJSON() string {
	ensureTuneJSONCache()
	return featsTuneJSON
}

func GameModifiersTuneJSON() string {
	ensureTuneJSONCache()
	return gameModifiersTuneJSON
}

// BattleReadyTuneJSON is DN_BattleReadyUpdate_DT, which the client's backup
// load puts in the BattleReadyTune slot.
func BattleReadyTuneJSON() string {
	ensureTuneJSONCache()
	return battleReadyTuneJSON
}

func KillScoringTuneJSON() string {
	ensureTuneJSONCache()
	return killScoringTuneJSON
}

func WaveScoringTuneJSON() string {
	ensureTuneJSONCache()
	return waveScoringTuneJSON
}

func DefendScoringTuneJSON() string {
	ensureTuneJSONCache()
	return defendScoringTuneJSON
}

func RemainingPlayerScoringTuneJSON() string {
	ensureTuneJSONCache()
	return remainingPlayerScoringTuneJSON
}

func MedalScoringTuneJSON() string {
	ensureTuneJSONCache()
	return medalScoringTuneJSON
}

// buildProjectilesTuneJSON echoes the client's own projectile table
// (/Game/Generic/DataTables/Projectiles/DN_Projectile_OTS_DT, the asset its
// backup load reads). It used to send each row's name and nothing else,
// which is "SpawnProjectile(): Trying to spawn a projectile without OTS
// data!" on every shot once a reply was accepted (2026-09-24).
func buildProjectilesTuneJSON() string {
	return otsTableRowsJSON("Projectiles/DN_Projectile_OTS_DT.json")
}

func buildKillScoringTuneJSON() string {
	scorings := AllPvEKillScorings()
	if len(scorings) == 0 {
		return "[]"
	}
	rows := make([]map[string]any, 0, len(scorings))
	for _, s := range scorings {
		rows = append(rows, map[string]any{
			"RowName":            s.RowName,
			"m_starterKillScore": s.StarterKillScore,
			"m_deductionTime":    s.DeductionTime,
			"m_scoreToDeduct":    s.ScoreToDeduct,
		})
	}
	data, _ := json.Marshal(rows)
	return string(data)
}

func buildWaveScoringTuneJSON() string {
	scorings := AllPvEWaveScorings()
	if len(scorings) == 0 {
		return "[]"
	}
	rows := make([]map[string]any, 0, len(scorings))
	for _, s := range scorings {
		rows = append(rows, map[string]any{
			"RowName":            s.RowName,
			"m_starterWaveScore": s.StarterWaveScore,
			"m_deductionTime":    s.DeductionTime,
			"m_scoreToDeduct":    s.ScoreToDeduct,
		})
	}
	data, _ := json.Marshal(rows)
	return string(data)
}

func buildDefendScoringTuneJSON() string {
	scorings := AllPvEDefendScorings()
	if len(scorings) == 0 {
		return "[]"
	}
	rows := make([]map[string]any, 0, len(scorings))
	for _, s := range scorings {
		rows = append(rows, map[string]any{
			"RowName":              s.RowName,
			"m_starterDefendScore": s.StarterDefendScore,
			"m_deductionTime":      s.DeductionTime,
			"m_scoreToDeduct":      s.ScoreToDeduct,
		})
	}
	data, _ := json.Marshal(rows)
	return string(data)
}

func buildRemainingPlayerScoringTuneJSON() string {
	scorings := AllPvERemainingPlayerScorings()
	if len(scorings) == 0 {
		return "[]"
	}
	rows := make([]map[string]any, 0, len(scorings))
	for _, s := range scorings {
		rows = append(rows, map[string]any{
			"RowName":                       s.RowName,
			"m_starterRemainingPlayerScore": s.StarterRemainingPlayerScore,
			"m_deductionTime":               s.DeductionTime,
			"m_scoreToDeduct":               s.ScoreToDeduct,
		})
	}
	data, _ := json.Marshal(rows)
	return string(data)
}

func buildMedalScoringTuneJSON() string {
	scorings := AllPvEMedalScorings()
	if len(scorings) == 0 {
		return "[]"
	}
	rows := make([]map[string]any, 0, len(scorings))
	for _, s := range scorings {
		rows = append(rows, map[string]any{
			"RowName":      s.RowName,
			"m_medalScore": s.MedalScore,
		})
	}
	data, _ := json.Marshal(rows)
	return string(data)
}
