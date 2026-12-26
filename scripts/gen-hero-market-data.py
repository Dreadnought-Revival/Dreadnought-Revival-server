#!/usr/bin/env python3
"""Generate the Market's hero-ship text and images from the client's own data.

The Market is fed in the original store's ("Aviary") format: an offer's
"name" and "description" are objects keyed by locale ({"en": ..., "de": ...}),
and its pictures are URLs. The game ships both halves of that for every hero
ship, just not in that shape:

  - text: each hero loadout blueprint names localization keys
    (m_itemUIData.m_headline / m_subline / m_description), resolved here in
    every language the client ships (Content/Localization/DreadGame/<lang>/
    DreadGame.locres), English falling back to the blueprint's own source
    string for a key no .locres has;
  - picture: m_itemUIData.m_highResIcon, a cooked Texture2D (PF_DXT5 or
    PF_DXT1, one inline mip), decoded here to PNG.

Also resolves the few Market texts that are not hero blueprints (STRINGS), such
as the one original bundle description the client still carries.

Writes data/assets/HeroMarketData.json and data/market-images/<icon>.png, and
for the cosmetics data/vanity/VanityTexts.json, CaptainTemplates.json and
VanityMeshSlots.json. Pure stdlib.

    python3 scripts/gen-hero-market-data.py [/path/to/DreadGame]
"""
import json
import os
import struct
import sys
import zlib

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
GAME = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(REPO), "DreadGame")
LOC = os.path.join(GAME, "Content", "Localization", "DreadGame")
HEROES = os.path.join(REPO, "data", "loadouts", "HeroLoadouts_cooked.jsonl")
OUT_JSON = os.path.join(REPO, "data", "assets", "HeroMarketData.json")
OUT_IMG = os.path.join(REPO, "data", "market-images")
VANITY = os.path.join(REPO, "data", "vanity", "VanityItems_cooked.jsonl")
OUT_VANITY_TEXT = os.path.join(REPO, "data", "vanity", "VanityTexts.json")
OUT_TEMPLATES = os.path.join(REPO, "data", "vanity", "CaptainTemplates.json")
OUT_MESH_SLOTS = os.path.join(REPO, "data", "vanity", "VanityMeshSlots.json")
TEMPLATES = {g: os.path.join(GAME, "Content", "Generic", "Captain", "CharacterTemplates", "Captain_Template_%s_01.uasset" % g)
             for g in ("Male", "Female")}


# GUESS: which picture the original store showed on a credit pack is not known;
# this is the client's large credits icon.
CREDITS_ICON = "/Game/UserInterface/Textures/Generic/UI_Generic_Icon_Credits_Large"
# The GP PACKS tab's information tile (mmogbrain/contract_tile.go).
GP_ICON = "/Game/UserInterface/Textures/Generic/UI_Generic_Icon_GP_Large"


# Heroes whose blueprint names no icon of its own (Jerina: no m_highResIcon,
# no m_icon), by loadout id. A hero tile with no picture URL shows loading dots
# for ever (mmogbrain/credit_packs.go, the same widget).
# GUESS: the picture of its hull and tier (Jerina is a tier-IV SniperMedium).
ICON_FALLBACK = {
    67043342: "/Game/Generic/UI/ships/Tiers/UI_SniperM_T4.UI_SniperM_T4",
}


# Market texts outside the hero blueprints, by localization key.
STRINGS = {
    # "Kick-start your career as a mercenary captain. ... The Vanguard Bundle
    # contains everything a new recruit needs to become a legend."
    "VanguardBundleDescription": "C0E97B7A405588EF5A18D0BAFD3D5349",
}


def read_fstring(d, o):
    n = struct.unpack_from("<i", d, o)[0]
    o += 4
    if n == 0:
        return "", o
    if n < 0:
        return d[o:o - 2 * n].decode("utf-16le").rstrip("\0"), o - 2 * n
    return d[o:o + n].decode("latin1").rstrip("\0"), o + n


def parse_locres(path):
    """UE 4.13 .locres (no magic): namespaces -> keys -> (hash, string)."""
    d = open(path, "rb").read()
    o = 0
    out = {}
    (namespaces,) = struct.unpack_from("<I", d, o)
    o += 4
    for _ in range(namespaces):
        ns, o = read_fstring(d, o)
        (keys,) = struct.unpack_from("<I", d, o)
        o += 4
        for _ in range(keys):
            key, o = read_fstring(d, o)
            o += 4  # source string hash
            text, o = read_fstring(d, o)
            if ns == "":
                out[key] = text
    return out


def rgb565(c):
    r, g, b = (c >> 11) & 31, (c >> 5) & 63, c & 31
    return (r << 3 | r >> 2, g << 2 | g >> 4, b << 3 | b >> 2)


def color_block(b, opaque_four):
    c0, c1, bits = struct.unpack_from("<HHI", b)
    p0, p1 = rgb565(c0), rgb565(c1)
    if c0 > c1 or opaque_four:
        p2 = tuple((2 * x + y) // 3 for x, y in zip(p0, p1))
        p3 = tuple((x + 2 * y) // 3 for x, y in zip(p0, p1))
        pal, alpha = [p0, p1, p2, p3], [255] * 4
    else:
        pal = [p0, p1, tuple((x + y) // 2 for x, y in zip(p0, p1)), (0, 0, 0)]
        alpha = [255, 255, 255, 0]
    return [(pal[(bits >> 2 * i) & 3], alpha[(bits >> 2 * i) & 3]) for i in range(16)]


def alpha_block(b):
    a0, a1 = b[0], b[1]
    bits = int.from_bytes(b[2:8], "little")
    if a0 > a1:
        pal = [a0, a1] + [((7 - i) * a0 + i * a1) // 7 for i in range(1, 7)]
    else:
        pal = [a0, a1] + [((5 - i) * a0 + i * a1) // 5 for i in range(1, 5)] + [0, 255]
    return [pal[(bits >> 3 * i) & 7] for i in range(16)]


def decode_texture(path):
    """Width, height, RGBA rows of a cooked UI Texture2D (one inline mip)."""
    d = open(path, "rb").read()
    raw = decode_bgra(d)
    if raw:
        return raw
    for fmt, block in ((b"PF_DXT5", 16), (b"PF_DXT1", 8)):
        tag = struct.pack("<i", len(fmt) + 1) + fmt + b"\0"
        # The name table spells the format the same way; the platform data's
        # copy is the last one.
        i = d.rfind(tag)
        if i < 0:
            continue
        w, h = struct.unpack_from("<ii", d, i - 12)
        o = i + len(tag)
        o += 4  # first mip
        (mips,) = struct.unpack_from("<i", d, o)
        o += 4
        if mips < 1:
            return None
        o += 4  # bCooked
        _flags, count, _size, offset = struct.unpack_from("<IiiQ", d, o)
        data = d[offset:offset + count]
        bw, bh = (w + 3) // 4, (h + 3) // 4
        if len(data) < bw * bh * block:
            return None
        px = [bytearray(w * 4) for _ in range(h)]
        for by in range(bh):
            for bx in range(bw):
                b = data[(by * bw + bx) * block:(by * bw + bx + 1) * block]
                if block == 16:
                    alphas = alpha_block(b[:8])
                    colors = color_block(b[8:], True)
                    texels = [(c, a) for (c, _), a in zip(colors, alphas)]
                else:
                    texels = color_block(b, False)
                for t, (c, a) in enumerate(texels):
                    x, y = bx * 4 + t % 4, by * 4 + t // 4
                    if x < w and y < h:
                        px[y][x * 4:x * 4 + 4] = bytes((*c, a))
        return w, h, px
    return None


def decode_bgra(d):
    """The same, for an uncompressed PF_B8G8R8A8 texture (the currency icons)."""
    tag = struct.pack("<i", 12) + b"PF_B8G8R8A8\0"
    i = d.rfind(tag)
    if i < 0:
        return None
    w, h = struct.unpack_from("<ii", d, i - 12)
    o = i + len(tag) + 4
    (mips,) = struct.unpack_from("<i", d, o)
    _flags, count, _size, offset = struct.unpack_from("<IiiQ", d, o + 8)
    data = d[offset:offset + count]
    if mips < 1 or w < 1 or h < 1 or len(data) < w * h * 4:
        return None
    rows = []
    for y in range(h):
        row = bytearray(data[y * w * 4:(y + 1) * w * 4])
        row[0::4], row[2::4] = row[2::4], row[0::4]
        rows.append(row)
    return w, h, rows


def centred(width, height, w, h, rows):
    """The image in the middle of a transparent canvas, the hero pictures'
    size, so a square icon is not stretched over a wide tile."""
    canvas = [bytearray(width * 4) for _ in range(height)]
    x, y = (width - w) // 2, (height - h) // 2
    for i, row in enumerate(rows):
        canvas[y + i][x * 4:(x + w) * 4] = row
    return width, height, canvas


def write_png(path, w, h, rows):
    raw = b"".join(b"\0" + bytes(r) for r in rows)

    def chunk(kind, body):
        return struct.pack(">I", len(body)) + kind + body + struct.pack(">I", zlib.crc32(kind + body))

    png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0))
    png += chunk(b"IDAT", zlib.compress(raw, 9)) + chunk(b"IEND", b"")
    open(path, "wb").write(png)


def asset_file(object_path):
    # /Game/Generic/UI/ships/Tiers/UI_X.UI_X -> <GAME>/Content/Generic/UI/ships/Tiers/UI_X.uasset
    package = object_path.split(".")[0]
    return os.path.join(GAME, "Content", package[len("/Game/"):] + ".uasset"), os.path.basename(package)


def main():
    languages = sorted(l for l in os.listdir(LOC) if os.path.isfile(os.path.join(LOC, l, "DreadGame.locres")))
    tables = {l: parse_locres(os.path.join(LOC, l, "DreadGame.locres")) for l in languages}

    def localized(key):
        texts = {l: tables[l][key] for l in languages if tables[l].get(key)}
        return texts or None

    os.makedirs(OUT_IMG, exist_ok=True)
    heroes = {}
    for line in open(HEROES):
        row = json.loads(line)
        item_id = row.get("m_itemSystemData", {}).get("m_itemID")
        ui = row.get("m_itemUIData") or {}
        if not item_id:
            continue
        with open(os.path.join(GAME, row["file"][len("DreadGame/"):]), "rb") as f:
            asset = f.read()
        entry = {}
        for field, key in (("name", "m_headline"), ("subline", "m_subline"), ("description", "m_description")):
            # English falls back to the blueprint's own source string, as for
            # the cosmetics: the client shows that where no .locres has the
            # key. It is NOT always m_name: 67043330's m_name is "Fall of
            # Troy" and its headline "Rise of Troy" (2026-12-26).
            text = localized(ui.get(key, "")) or {}
            if ui.get(key) and not text.get("en"):
                source = source_text(asset, ui[key])
                if source and source.strip():
                    text["en"] = source
            if text:
                entry[field] = text
        icon = ui.get("m_highResIcon") or ui.get("m_icon") or ICON_FALLBACK.get(item_id)
        if icon:
            path, name = asset_file(icon)
            out = os.path.join(OUT_IMG, name + ".png")
            if os.path.exists(out):
                entry["image"] = name + ".png"
            elif os.path.exists(path):
                decoded = decode_texture(path)
                if decoded:
                    write_png(out, *decoded)
                    entry["image"] = name + ".png"
        heroes[str(item_id)] = entry
        print(item_id, entry.get("name", {}).get("en"), entry.get("image"))
    # The CREDIT PACKS tiles (mmogbrain/credit_packs.go): the client draws a
    # picture by URL for them, so its own credits icon is served as one.
    for icon in (CREDITS_ICON, GP_ICON):
        path, name = asset_file(icon)
        decoded = decode_texture(path)
        if decoded:
            write_png(os.path.join(OUT_IMG, name + ".png"), *centred(512, 320, *decoded))
    strings = {name: localized(key) for name, key in STRINGS.items() if localized(key)}
    write_vanity(localized)
    with open(OUT_JSON, "w") as f:
        json.dump({"heroes": heroes, "strings": strings}, f, ensure_ascii=False, indent=1, sort_keys=True)
    print(len(heroes), "heroes ->", OUT_JSON)


def source_text(data, key):
    """The English source string an asset carries beside a text's key (FText:
    namespace, key, source). The client shows it where no .locres has the key."""
    encoded = key.encode() + b"\0"
    needle = struct.pack("<i", len(encoded)) + encoded
    i = data.find(needle)
    if i < 0:
        return None
    o = i + len(needle)
    n = struct.unpack_from("<i", data, o)[0]
    if n == 0 or not -4096 < n < 4096:
        return None
    return read_fstring(data, o)[0] or None


def mesh_slot(data):
    """m_meshType (EYMeshPartType) of a hull part asset: "HULL", "STERN",
    "FORECASTLE" or "BRIDGE". A cooked asset leaves out a property that has its
    default, and the default is the enum's first value, YMPT_HULL.

    Read here because VanityItems_cooked.jsonl has 0 for every part. The asset
    name does not tell: Scout Heavy's Eagle and Hermes figureheads and
    Demeter_Bridge_FH are bridges."""
    o = 4

    def i32():
        nonlocal o
        v = struct.unpack_from("<i", data, o)[0]
        o += 4
        return v

    if i32() != -4:  # legacy version
        i32()
    i32()
    i32()
    custom = i32()
    o += custom * 20
    i32()  # total header size
    _, o = read_fstring(data, o)  # folder name
    i32()  # package flags
    count, offset = i32(), i32()
    names = []
    for _ in range(count):
        name, offset = read_fstring(data, offset)
        names.append(name)
        offset += 4  # hashes
    if "m_meshType" not in names or "ByteProperty" not in names:
        return "HULL"
    tag = struct.pack("<iiii", names.index("m_meshType"), 0, names.index("ByteProperty"), 0)
    p = data.find(tag)
    if p < 0:
        return "HULL"
    # size, array index, enum name, has-guid byte, value name
    value = names[struct.unpack_from("<i", data, p + 16 + 8 + 8 + 1)[0]]
    return value[len("YMPT_"):]


def write_vanity(localized):
    """Cosmetics: their texts in every language, and which captain items each
    gender's template (Captain_Template_<g>_01, a YCharacterTemplate with
    m_meshes / m_materials) lets a captain wear.

    VanityTexts.json: {"<item id>": {"name": {...}, "subline": {...},
    "description": {...}}} from m_itemUIData's keys; English falls back to the
    source string in the asset itself (source_text). VanityMeshSlots.json:
    {"<hull part id>": "BRIDGE"|...} from m_meshType. CaptainTemplates.json:
    {"Male": [ids], "Female": [ids]} -- the template's references are imports,
    so its name table is matched against the cosmetics' export names.
    """
    rows = [json.loads(l) for l in open(VANITY)]
    texts = {}
    by_name = {}
    slots = {}
    for row in rows:
        item_id = row.get("m_itemSystemData", {}).get("m_itemID")
        if not item_id:
            continue
        by_name.setdefault(row["export"], []).append(item_id)
        ui = row.get("m_itemUIData") or {}
        with open(os.path.join(GAME, row["file"][len("DreadGame/"):]), "rb") as f:
            asset = f.read()
        if item_id >> 24 == 20:
            slots[str(item_id)] = mesh_slot(asset)
        entry = {}
        for field, key in (("name", "m_headline"), ("subline", "m_subline"), ("description", "m_description")):
            text = localized(ui.get(key, "")) or {}
            if ui.get(key) and not text.get("en"):
                source = source_text(asset, ui[key])
                if source and source.strip():  # several descriptions are one space
                    text["en"] = source
            if text:
                entry[field] = text
        if entry:
            texts[str(item_id)] = entry
    with open(OUT_MESH_SLOTS, "w") as f:
        json.dump(slots, f, indent=0, sort_keys=True)
    with open(OUT_VANITY_TEXT, "w") as f:
        json.dump(texts, f, ensure_ascii=False, sort_keys=True)
    templates = {}
    for gender, path in TEMPLATES.items():
        data = open(path, "rb").read()
        names = set()
        word = bytearray()
        for b in data:
            if 32 < b < 127:
                word.append(b)
                continue
            if len(word) > 3:
                names.add(word.decode())
            word = bytearray()
        ids = sorted({i for n in names for i in by_name.get(n, []) if 50 <= (i >> 24) <= 55})
        templates[gender] = ids
    with open(OUT_TEMPLATES, "w") as f:
        json.dump(templates, f, indent=1, sort_keys=True)
    print(len(texts), "cosmetic texts ->", OUT_VANITY_TEXT)
    print(len(slots), "hull part slots ->", OUT_MESH_SLOTS)
    print({g: len(v) for g, v in templates.items()}, "template items ->", OUT_TEMPLATES)


if __name__ == "__main__":
    main()
