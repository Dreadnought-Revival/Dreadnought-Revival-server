package main

import (
	"bufio"
	"encoding/binary"
	"encoding/json"
	"os"
	"path"
	"path/filepath"
	"regexp"
	"strings"
	"testing"
	"unicode/utf16"

	dreadconfig "github.com/Dreadnought-Revival/Dreadnought-Revival-server/shared/dreadgameconfig"
)

// The names and texts of the Market against the client's own data (player
// report, 2026-12-26: one hero page headed "Fall of Troy" over a panel saying
// "Rise of Troy"). The client names a ship after its blueprint's headline
// (m_itemUIData.m_headline): the text its .locres has for that key, else the
// source string stored in the blueprint beside it. m_name is something else.

// fstringAt reads an Unreal FString at o and returns it and what follows.
func fstringAt(b []byte, o int) (string, int) {
	n := int(int32(binary.LittleEndian.Uint32(b[o:])))
	o += 4
	switch {
	case n == 0:
		return "", o
	case n > 0:
		return strings.TrimRight(string(b[o:o+n]), "\x00"), o + n
	}
	units := make([]uint16, -n)
	for i := range units {
		units[i] = binary.LittleEndian.Uint16(b[o+2*i:])
	}
	return strings.TrimRight(string(utf16.Decode(units)), "\x00"), o - 2*n
}

// englishLocres reads namespace "" of a UE 4.13 .locres: key to text.
func englishLocres(t *testing.T, file string) map[string]string {
	t.Helper()
	b, err := os.ReadFile(file)
	if err != nil {
		t.Fatal(err)
	}
	out := map[string]string{}
	o := 4
	for range binary.LittleEndian.Uint32(b) {
		namespace, next := fstringAt(b, o)
		keys := binary.LittleEndian.Uint32(b[next:])
		o = next + 4
		for range keys {
			key, afterKey := fstringAt(b, o)
			text, afterText := fstringAt(b, afterKey+4) // +4: source hash
			o = afterText
			if namespace == "" {
				out[key] = text
			}
		}
	}
	return out
}

type clientShipText struct {
	name, subline, description, picture string
}

// clientShipTexts is what the client itself shows for each loadout of one
// cooked loadout dump, read from the game's assets.
func clientShipTexts(t *testing.T, dump string) map[int32]clientShipText {
	t.Helper()
	content := os.Getenv("DN_CLIENT_CONTENT")
	if content == "" {
		content = "/root/projects/DreadGame/Content"
	}
	if _, err := os.Stat(content); err != nil {
		t.Skipf("client Content not found at %s; set DN_CLIENT_CONTENT", content)
	}
	english := englishLocres(t, filepath.Join(content, "Localization/DreadGame/en/DreadGame.locres"))
	f, err := os.Open(filepath.Join(dreadconfig.LoadoutsDir(), dump))
	if err != nil {
		t.Fatal(err)
	}
	defer func() { _ = f.Close() }()
	out := map[int32]clientShipText{}
	scanner := bufio.NewScanner(f)
	scanner.Buffer(make([]byte, 0, 64*1024), 4*1024*1024)
	for scanner.Scan() {
		var row struct {
			File string `json:"file"`
			UI   struct {
				Headline    string `json:"m_headline"`
				Subline     string `json:"m_subline"`
				Description string `json:"m_description"`
				Icon        string `json:"m_highResIcon"`
			} `json:"m_itemUIData"`
			SystemData struct {
				ItemID int32 `json:"m_itemID"`
			} `json:"m_itemSystemData"`
		}
		if err := json.Unmarshal(scanner.Bytes(), &row); err != nil {
			t.Fatal(err)
		}
		if !strings.Contains(row.File, "/Loadouts/Hero/") && !strings.Contains(row.File, "/Loadouts/Precast/T") {
			continue
		}
		asset, err := os.ReadFile(filepath.Join(content, strings.TrimPrefix(row.File, "DreadGame/Content/")))
		if err != nil {
			t.Fatal(err)
		}
		text := func(key string) string {
			if key == "" {
				return ""
			}
			if s := english[key]; s != "" {
				return s
			}
			encoded := make([]byte, 4)
			binary.LittleEndian.PutUint32(encoded, uint32(len(key)+1))
			i := strings.Index(string(asset), string(encoded)+key+"\x00")
			if i < 0 {
				return ""
			}
			s, _ := fstringAt(asset, i+4+len(key)+1)
			return strings.TrimSpace(s)
		}
		picture := ""
		if row.UI.Icon != "" {
			picture = strings.TrimPrefix(path.Ext(row.UI.Icon), ".") + ".png"
		}
		out[row.SystemData.ItemID] = clientShipText{
			name:        text(row.UI.Headline),
			subline:     text(row.UI.Subline),
			description: text(row.UI.Description),
			picture:     picture,
		}
	}
	if err := scanner.Err(); err != nil {
		t.Fatal(err)
	}
	return out
}

func offerText(seed gatewayCatalogEntitySeed, key string) string {
	text, _ := gatewayMarketEntity(seed, true)[key].(dreadconfig.Localized)
	return text["en"]
}

// Every hero ship offer carries the name, class, description and picture of
// that hero's own blueprint.
func TestHeroOffersMatchTheClientsOwnData(t *testing.T) {
	client := clientShipTexts(t, "HeroLoadouts_cooked.jsonl")
	seeds := heroCatalogSeeds("")
	for _, seed := range seeds {
		c, ok := client[seed.itemID]
		if !ok || c.name == "" {
			t.Errorf("hero %d: no client name to compare with", seed.itemID)
			continue
		}
		if got := offerText(seed, "name"); got != c.name {
			t.Errorf("hero %d: offered as %q, the client calls it %q", seed.itemID, got, c.name)
		}
		if seed.displayName != c.name {
			t.Errorf("hero %d: display name %q, the client calls it %q", seed.itemID, seed.displayName, c.name)
		}
		// A blueprint with no description of its own is described by its class.
		want := c.description
		if want == "" {
			want = c.subline
		}
		if got := strings.TrimSpace(offerText(seed, "description")); got != want {
			t.Errorf("hero %d (%s): description %.60q, the client's is %.60q", seed.itemID, c.name, got, want)
		}
		// GUESS in the generator: the one blueprint without an icon (Jerina)
		// borrows its hull's.
		if c.picture != "" && seed.image != c.picture {
			t.Errorf("hero %d (%s): picture %q, its blueprint's is %q", seed.itemID, c.name, seed.image, c.picture)
		}
	}
	if len(seeds) < 40 {
		t.Fatalf("only %d hero offers checked", len(seeds))
	}
}

// The same without the game's files: the two heroes whose headline is not
// their loadout name, and the loadout name a player's own ship keeps.
func TestHeroOfferNameIsTheHeadline(t *testing.T) {
	seeds := map[int32]gatewayCatalogEntitySeed{}
	for _, seed := range heroCatalogSeeds("") {
		seeds[seed.itemID] = seed
		// The client files an offer whose English description says "Bundle"
		// under Bundles (listedDescription), so no ship's text may.
		if d := offerText(seed, "description"); strings.Contains(d, "Bundle") {
			t.Errorf("hero %d: description would list the ship as a bundle", seed.itemID)
		}
	}
	for id, names := range map[int32][2]string{
		67043330: {"Rise of Troy", "Fall of Troy"},
		67043390: {"XA-5 Tironis", "XA-5"},
	} {
		if got := offerText(seeds[id], "name"); got != names[0] {
			t.Errorf("hero %d offered as %q, want %q", id, got, names[0])
		}
		// The client compares a loadout's name with the blueprint's m_name to
		// decide whether to localize it, so ships keep that one.
		if got, _ := dreadconfig.CookedHeroName(id); got != names[1] {
			t.Errorf("hero %d loadout name %q, want %q", id, got, names[1])
		}
	}
}

// What each bundle says about its ships is true of the ships it grants.
func TestBundleTextsMatchTheirShips(t *testing.T) {
	// "Zaratan Hero Ship (Tier-IV Oberon destroyer)"
	claim := regexp.MustCompile(`(\w[\w ]*?) Hero Ship \(Tier-([IV]+) (Oberon|Jupiter Arms|Akula-Vektor) ([a-z ]+)\)`)
	tiers := map[string]int32{"I": 1, "II": 2, "III": 3, "IV": 4, "V": 5}
	makers := map[string]string{"Oberon": "Oberon", "Jupiter Arms": "JupiterArms", "Akula-Vektor": "AkulaVektor"}
	seeds := map[int32]gatewayCatalogEntitySeed{}
	for _, seed := range marketBundleCatalogSeeds("") {
		seeds[seed.itemID] = seed
	}
	claims := 0
	for _, b := range marketBundles {
		heroes, _ := b.contents()
		if len(heroes) != len(b.heroes) {
			t.Fatalf("%s: %d of %d ships resolved", b.name, len(heroes), len(b.heroes))
		}
		ships := map[string]heroShipLoadout{}
		for i, id := range heroes {
			h, _ := heroByID(id)
			text, _ := dreadconfig.HeroMarketData(id)
			ships[text.Name["en"]] = h
			if !strings.Contains(b.description, text.Name["en"]) {
				t.Errorf("%s: description does not name its ship %q", b.name, text.Name["en"])
			}
			if i == 0 && seeds[b.id].image != text.Image {
				t.Errorf("%s: picture %q, its first ship's is %q", b.name, seeds[b.id].image, text.Image)
			}
		}
		for _, m := range claim.FindAllStringSubmatch(b.description, -1) {
			claims++
			var h heroShipLoadout
			found := false
			for name, ship := range ships {
				if strings.HasSuffix(m[1], name) {
					h, found = ship, true
				}
			}
			if !found {
				t.Errorf("%s: names a ship %q that it does not grant", b.name, m[1])
				continue
			}
			text, _ := dreadconfig.HeroMarketData(h.loadoutID)
			if h.tier != tiers[m[2]] || h.manufacturer != makers[m[3]] || !strings.EqualFold(text.Subline["en"], m[4]) {
				t.Errorf("%s: says %s is Tier-%s %s %s; it is tier %d %s %s",
					b.name, h.name, m[2], m[3], m[4], h.tier, h.manufacturer, text.Subline["en"])
			}
		}
	}
	if claims < 5 {
		t.Errorf("only %d ship claims read from the bundle descriptions", claims)
	}
}

// A base hull is offered under a localization key, which the client resolves
// itself: the key's text must be that hull's own name.
func TestHullOffersMatchTheClientsOwnData(t *testing.T) {
	client := clientShipTexts(t, "PrecastLoadouts_cooked.jsonl")
	content := os.Getenv("DN_CLIENT_CONTENT")
	if content == "" {
		content = "/root/projects/DreadGame/Content"
	}
	english := englishLocres(t, filepath.Join(content, "Localization/DreadGame/en/DreadGame.locres"))
	offers := map[int32]gatewayCatalogEntitySeed{}
	for _, seed := range gatewayItemCatalogSeeds("") {
		offers[seed.itemID] = seed
	}
	checked := 0
	for _, hull := range baseShipLoadouts {
		c, ok := client[hull.loadoutID]
		if !ok {
			t.Logf("hull %d (%s): not in the cooked dump", hull.loadoutID, hull.name)
			continue
		}
		if c.name != hull.name {
			t.Errorf("hull %d: the server calls it %q, the client %q", hull.loadoutID, hull.name, c.name)
		}
		seed, ok := offers[hull.loadoutID]
		if !ok {
			continue
		}
		checked++
		if key, _ := gatewayMarketEntity(seed, true)["name"].(string); english[key] != c.name {
			t.Errorf("hull %d (%s): offer key %q reads %q", hull.loadoutID, c.name, key, english[key])
		}
	}
	if checked == 0 {
		t.Fatal("no hull offers checked")
	}
	t.Logf("%d hull offers checked", checked)
}
