package dreadgameconfig

import (
	"encoding/json"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"sync"
)

// Captain templates and cosmetic texts, from the client's own data
// (scripts/gen-hero-market-data.py writes both).
//
// CaptainTemplates.json: the captain items each gender's template
// (Captain_Template_<Male|Female>_01, a YCharacterTemplate: m_meshes,
// m_materials) lets a captain wear. Items in neither template -- the NPC
// officers' and traders' heads, the male C00a/C00b/C01 heads, the seasonal
// "_Outfit" variants, Outfit_Base_Military, test hair -- showed up in the
// captain editor once owned, as options with no head, no picture, or a suit
// tab with nothing in it (operator, 2026-10-06).
//
// VanityTexts.json: each cosmetic's name, subline and description in every
// language the client ships, from its m_itemUIData keys -- what the Market
// needs as locale objects (see HeroMarketData). English missing from the
// .locres files is the source string in the asset itself, which is what the
// client shows.
//
// VanityMeshSlots.json: each hull part's m_meshType, the slot it fills.

type vanityText struct {
	Name        Localized `json:"name"`
	Subline     Localized `json:"subline"`
	Description Localized `json:"description"`
}

var (
	vanityExtrasOnce sync.Once
	captainTemplate  map[int32]bool
	vanityTexts      map[string]vanityText
	vanityMeshSlots  map[string]string
)

func loadVanityExtras() {
	captainTemplate = map[int32]bool{}
	var templates map[string][]int32
	if raw, err := os.ReadFile(filepath.Join(DataDir(), "vanity", "CaptainTemplates.json")); err == nil {
		_ = json.Unmarshal(raw, &templates)
	}
	for _, ids := range templates {
		for _, id := range ids {
			captainTemplate[id] = true
		}
	}
	if raw, err := os.ReadFile(filepath.Join(DataDir(), "vanity", "VanityTexts.json")); err == nil {
		_ = json.Unmarshal(raw, &vanityTexts)
	}
	if raw, err := os.ReadFile(filepath.Join(DataDir(), "vanity", "VanityMeshSlots.json")); err == nil {
		_ = json.Unmarshal(raw, &vanityMeshSlots)
	}
}

// VanityMeshSlot is the hull slot a part (category 20, shared form) fills,
// from its m_meshType: "bridge", "forecastle", "hull" or "stern". "" for
// anything else. The asset name does not say: the Scout Heavy Eagle and Hermes
// figureheads and Demeter_Bridge_FH are bridges.
func VanityMeshSlot(itemID int32) string {
	vanityExtrasOnce.Do(loadVanityExtras)
	return strings.ToLower(vanityMeshSlots[strconv.Itoa(int(itemID))])
}

// InCaptainTemplate reports whether some gender's captain template lists the
// item. False for every item when the template data is missing.
func InCaptainTemplate(itemID int32) bool {
	vanityExtrasOnce.Do(loadVanityExtras)
	return captainTemplate[itemID]
}

// captainTemplatesLoaded reports whether the template data was found.
func captainTemplatesLoaded() bool {
	vanityExtrasOnce.Do(loadVanityExtras)
	return len(captainTemplate) > 0
}

// VanityItemText is a cosmetic's localized name and description. The
// description falls back to the item's subline, then its name: the Market's
// offer converter (0x142A7D7E0, called from 0x142A5B960) reports "<DNT>
// Invalid Description Field in Json" for any description shorter than two
// characters, and many cosmetics have no English description or a blank one.
// A developer placeholder is never shown: the name is built from the asset's
// set and slot (placeholderName), the description falls back as above.
func VanityItemText(itemID int32) (name, description Localized, ok bool) {
	vanityExtrasOnce.Do(loadVanityExtras)
	t, ok := vanityTexts[strconv.Itoa(int(itemID))]
	name, description = t.Name, t.Description
	if isPlaceholderText(name["en"]) {
		if v, known := VanityItemByID(itemID); known {
			name = Localized{"en": placeholderName(v)}
		}
	} else if strings.Contains(name["en"], "(Placeholder)") {
		name = Localized{"en": strings.Join(strings.Fields(strings.ReplaceAll(name["en"], "(Placeholder)", "")), " ")}
	}
	if d := strings.ToLower(description["en"]); isPlaceholderText(description["en"]) ||
		strings.Contains(d, "(placeholder)") || strings.Contains(d, "placeholder description") {
		description = nil
	}
	for _, fallback := range []Localized{t.Subline, name} {
		if strings.TrimSpace(description["en"]) != "" {
			break
		}
		description = fallback
	}
	return name, description, ok
}

// isPlaceholderText reports a developer's stand-in English text.
func isPlaceholderText(en string) bool {
	return strings.Contains(en, "!!!") || strings.Contains(en, "[DNT]") || strings.TrimSpace(en) == "DNT"
}

// placeholderWords spells out the asset names' own shorthand: the hull lines
// by the class names the game shows for them.
var placeholderWords = map[string]string{
	"BASE":     "Base",
	"AssaultH": "Heavy Destroyer",
	"SniperM":  "Medium Artillery Cruiser",
	"SupportH": "Heavy Tactical Cruiser",
}

// placeholderName is a readable name for a cosmetic whose own name is a
// developer placeholder: "Medium Artillery Cruiser Retrofit Bridge", "Base
// Decal".
//
// GUESS: the whole name. The developers never wrote one; these words come from
// the asset's name and slot.
func placeholderName(v VanityItem) string {
	var words []string
	for _, w := range strings.Split(v.Name, "_") {
		switch w {
		case "VAN", "DA", "00", "001", "T", "H", "FH", "DCL", "PN", "EMB", "PTN", "Bridge", "Forecastle", "Hull", "Stern":
		default:
			if readable, ok := placeholderWords[w]; ok {
				w = readable
			}
			words = append(words, w)
		}
	}
	switch v.Category() {
	case 20:
		slot := VanityMeshSlot(v.ItemID)
		if slot != "" {
			slot = strings.ToUpper(slot[:1]) + slot[1:]
		}
		words = append(words, "Retrofit", slot)
	case 21:
		words = append(words, "Emblem")
	case 22:
		words = append(words, "Coating")
	case 23:
		words = append(words, "Pattern")
	case 24:
		words = append(words, "Decal")
	}
	return strings.TrimSpace(strings.Join(words, " "))
}
