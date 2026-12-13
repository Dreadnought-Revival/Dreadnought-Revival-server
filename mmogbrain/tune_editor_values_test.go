package main

import (
	"encoding/json"
	"strings"
	"testing"
)

// The editor tells integer fields from decimal ones by the game's own value
// as written in the cooked table. A decimal field whose value is whole
// ("1.0") must take 1.5 -- it refused that for 2,164 weapon and 11,960
// projectile values while the tables went through float64 (2026-12-11).
func TestTuneEditorKeepsDecimalFieldsDecimal(t *testing.T) {
	weapons := tuneOriginal()["WeaponsTune"]
	var row string
	for name, r := range weapons {
		if v, ok := r["m_hitzoneDamageMultiplier"].(json.Number); ok && strings.Contains(v.String(), ".") {
			row = name
			break
		}
	}
	if row == "" {
		t.Fatal("no weapon with a decimal m_hitzoneDamageMultiplier in the editor's tables (the 1.0 was turned into 1)")
	}
	if why := checkTuneChange(tuneChange{Table: "WeaponsTune", Row: row, Field: "m_hitzoneDamageMultiplier", Value: json.Number("1.5")}); why != "" {
		t.Errorf("1.5 for %s.m_hitzoneDamageMultiplier refused: %s", row, why)
	}

	// A real integer field still takes whole numbers only.
	var intRow, intField string
	for name, r := range weapons {
		for f, v := range r {
			if n, ok := v.(json.Number); ok && !strings.ContainsAny(n.String(), ".eE") && f != "Name" {
				intRow, intField = name, f
				break
			}
		}
		if intRow != "" {
			break
		}
	}
	if intRow == "" {
		t.Fatal("no integer weapon field found")
	}
	if why := checkTuneChange(tuneChange{Table: "WeaponsTune", Row: intRow, Field: intField, Value: json.Number("1.5")}); why == "" {
		t.Errorf("1.5 for the integer field %s.%s accepted", intRow, intField)
	}
}

// Officer effects are text up to 1,314 characters; the longest must be
// editable (the limit was 200).
func TestTuneEditorTakesLongOfficerEffects(t *testing.T) {
	longest, row := "", ""
	for name, r := range tuneOriginal()["OfficersTune"] {
		if s, ok := r["m_effects"].(string); ok && len(s) > len(longest) {
			longest, row = s, name
		}
	}
	if len(longest) <= 200 {
		t.Fatalf("longest officer effect is %d characters, want one over 200 to test", len(longest))
	}
	if why := checkTuneChange(tuneChange{Table: "OfficersTune", Row: row, Field: "m_effects", Value: longest}); why != "" {
		t.Errorf("%s.m_effects (%d characters, the game's own text) refused: %s", row, len(longest), why)
	}
}

// The page gets "whole" from the server: a browser reads 1000.0 as 1000.
func TestTuneWholeNumberField(t *testing.T) {
	for v, want := range map[any]bool{
		json.Number("1000.0"): false,
		json.Number("1.5"):    false,
		json.Number("1e3"):    false,
		json.Number("5"):      true,
		json.Number("-2"):     true,
		"5":                   false,
		true:                  false,
	} {
		if got := tuneWholeNumberField(v); got != want {
			t.Errorf("%#v: whole %v, want %v", v, got, want)
		}
	}
}
