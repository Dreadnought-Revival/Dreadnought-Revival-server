package dreadgameconfig

import (
	"strconv"
	"strings"
	"testing"
)

// Every ship's default look wears one hull part per mesh slot, and only a
// blueprint that names SOME of its parts needs the line's defaults: the
// Marauder's, which was sent two hulls and no bridge (2026-12-23).
func TestEveryDefaultLookHasOnePartPerSlot(t *testing.T) {
	const marauder = 67043393
	var checked int
	var partial []int32
	check := func(what string, id int32, a HeroAppearance, hasBlueprint bool, hull string) {
		info := appearanceDisplayInfo(a, hull, "JupiterArms")
		group, _, _ := strings.Cut(info, ";")
		got := strings.Split(group, "#")
		seen := map[string]bool{}
		for _, f := range got {
			v, err := strconv.Atoi(f)
			if err != nil {
				t.Fatalf("%s %d: mesh %q", what, id, group)
			}
			slot := VanityMeshSlot(int32(v))
			if slot == "" || seen[slot] {
				t.Errorf("%s %d (%s): part %d is slot %q, already worn: mesh %s", what, id, hull, v, slot, group)
			}
			seen[slot] = true
		}
		if len(got) != meshSlotCount {
			t.Errorf("%s %d: %d parts", what, id, len(got))
		}
		if !hasBlueprint {
			return
		}
		checked++
		// The blueprint's own parts, unchanged and first.
		for i, p := range a.MeshParts {
			if got[i] != itoa(p) {
				t.Errorf("%s %d: blueprint part %d not kept: %s", what, id, p, group)
			}
		}
		if n := len(a.MeshParts); n > 0 && n < meshSlotCount {
			partial = append(partial, id)
		}
	}
	heroAppearanceOnce.Do(loadHeroAppearances)
	for id := range heroAppearances {
		a, _ := HeroShipAppearance(id)
		// The hull line decides only the defaults; a partial blueprint is
		// checked against its own line below.
		hull := "SupportLight"
		check("hero", id, a, true, hull)
	}
	ShipBlueprintAppearance(0)
	for id := range precastAppearances {
		a, _ := ShipBlueprintAppearance(id)
		check("base", id, a, true, "SupportLight")
	}
	for hull := range defaultMeshByHull {
		check("line default", 0, HeroAppearance{}, false, hull)
	}
	if checked < 100 || len(defaultMeshByHull) != 15 {
		t.Fatalf("checked %d blueprints and %d hull lines", checked, len(defaultMeshByHull))
	}
	if len(partial) != 1 || partial[0] != marauder {
		t.Errorf("blueprints naming only some parts: %v, want only the Marauder", partial)
	}
	info, _ := HeroShipDisplayInfo(marauder, "SupportLight", "JupiterArms")
	if mesh, _, _ := strings.Cut(info, ";"); mesh != "352256527#352256530#352256170#352256173" {
		t.Errorf("Marauder mesh %s, want its forecastle and hull, the default bridge and stern", mesh)
	}
}

func TestMeshSlotsComeFromTheAssets(t *testing.T) {
	for id, want := range map[int32]string{
		352256454: "bridge", // VAN_FH_ScoutH_Eagle_DA
		352256518: "bridge", // VAN_FH_ScoutH_Hermes_DA
		352256293: "bridge", // VAN_H_ScoutH_Demeter_Bridge_FH_DA
		352256511: "forecastle",
		352256296: "hull", // no m_meshType: the default
		352256295: "stern",
	} {
		if got := VanityMeshSlot(id); got != want {
			t.Errorf("%d: slot %q, want %q", id, got, want)
		}
	}
	for _, v := range VanityItems() {
		if v.Category() == 20 && VanityMeshSlot(v.ItemID) == "" {
			t.Errorf("%s has no mesh slot", v.Name)
		}
	}
}

func TestWithdrawnItemsStayPlayerItems(t *testing.T) {
	for id := range withdrawnVanityItems {
		v, ok := VanityItemByID(id)
		if !ok || !VanityItemIsPlayerFacing(v) || !VanityItemIsSold(v) {
			t.Errorf("%d: known=%v; a withdrawn item must stay player-facing, or owners lose it and are refunded", id, ok)
		}
	}
	// The Titan set stays on sale (operator decision pending).
	if VanityItemIsWithdrawn(352256197) {
		t.Error("Titan withdrawn")
	}
}

// No sold cosmetic shows a developer placeholder, and every one has a
// description the Market accepts.
func TestNoPlaceholderTextIsShown(t *testing.T) {
	named := 0
	for _, v := range VanityItems() {
		if !VanityItemIsSold(v) {
			continue
		}
		name, description, _ := VanityItemText(v.ItemID)
		for _, s := range []string{name["en"], description["en"]} {
			if isPlaceholderText(s) || strings.Contains(strings.ToLower(s), "placeholder") {
				t.Errorf("%s: %q", v.Name, s)
			}
		}
		if name["en"] != "" {
			named++
			if len(strings.TrimSpace(description["en"])) < 2 {
				t.Errorf("%s: description %q", v.Name, description["en"])
			}
		}
	}
	for id, want := range map[int32]string{
		419365112: "Protector", 385810647: "Blaze", 855572538: "Harvest", 419365111: "Keep 'em Flying!",
		352256388: "Medium Artillery Cruiser Retrofit " + titleSlot(352256388), 419365058: "Knucklehead Black Decal",
	} {
		if name, _, _ := VanityItemText(id); name["en"] != want {
			t.Errorf("%d: %q, want %q", id, name["en"], want)
		}
	}
	if named < 1300 {
		t.Errorf("only %d named", named)
	}
}

func titleSlot(id int32) string {
	s := VanityMeshSlot(id)
	return strings.ToUpper(s[:1]) + s[1:]
}
