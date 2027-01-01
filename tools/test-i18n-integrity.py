#!/usr/bin/env python3
"""
Test i18n completeness and charset coverage across PC and Headset.
Requirements:
  1. PC i18n.js:
     - 7 languages (en, zh-CN, zh-TW, de, es, fr, ja) have 100% identical key sets (missing = 0).
     - Placeholders {...} match en 100% across all languages.
     - Zero "Quest" occurrences except allowed device identifiers (e.g. device.quest.*).
  2. Headset strings.cpp:
     - 7 language tables (kEn, kZhCN, kZhTW, kDe, kEs, kFr, kJa) have 100% identical key sets (missing = 0).
     - Placeholders {...} match kEn 100% across all languages.
     - 100% of non-ASCII characters across all 7 tables are covered in charset.txt (missing = 0).
  3. Keyboard label/tooltip faces (r33 P1: localized bars drew with Face::Keys and rendered blank):
     - The face keyboard.cpp selects for bar labels and tooltips is derived from the source, never assumed.
     - Every kb.tip.* string, in all 7 languages, is covered 100% by the atlas of EVERY face that
       selection can pick; the emoji empty-state message rows must resolve to the UI atlas (no fallback).
"""

import json
import os
import re
import struct
import sys
import zlib


def strip_comments(text):
    out = []
    i = 0
    quote = None
    while i < len(text):
        c = text[i]
        if quote:
            out.append(c)
            if c == "\\" and i + 1 < len(text):
                i += 1
                out.append(text[i])
            elif c == quote:
                quote = None
            i += 1
        elif c in "\"'`":
            quote = c
            out.append(c)
            i += 1
        elif text.startswith("//", i):
            end = text.find("\n", i + 2)
            i = len(text) if end < 0 else end
        elif text.startswith("/*", i):
            end = text.find("*/", i + 2)
            if end < 0:
                raise ValueError("unterminated block comment")
            out.append(" ")
            i = end + 2
        else:
            out.append(c)
            i += 1
    return "".join(out)


def decode_grayscale_png(data):
    if not data.startswith(b"\x89PNG\r\n\x1a\n"):
        raise ValueError("not a PNG")
    pos, chunks, width, height = 8, [], None, None
    while pos < len(data):
        if pos + 12 > len(data):
            raise ValueError("truncated PNG chunk")
        size = struct.unpack_from(">I", data, pos)[0]
        kind = data[pos + 4:pos + 8]
        end = pos + 12 + size
        if end > len(data):
            raise ValueError("truncated PNG payload")
        payload = data[pos + 8:pos + 8 + size]
        crc = struct.unpack_from(">I", data, pos + 8 + size)[0]
        if zlib.crc32(kind + payload) & 0xffffffff != crc:
            raise ValueError(f"bad PNG CRC in {kind!r}")
        if kind == b"IHDR":
            width, height, depth, color, compression, filtering, interlace = struct.unpack(">IIBBBBB", payload)
            if not width or not height or depth != 8 or color != 0 or compression or filtering or interlace:
                raise ValueError("expected a non-interlaced 8-bit grayscale PNG with positive dimensions")
        elif kind == b"IDAT":
            chunks.append(payload)
        elif kind == b"IEND":
            break
        pos = end
    if width is None:
        raise ValueError("PNG has no IHDR")
    raw = zlib.decompress(b"".join(chunks))
    stride = width
    expected = height * (stride + 1)
    if len(raw) != expected:
        raise ValueError(f"decoded PNG size {len(raw)} != expected {expected}")
    previous = bytearray(stride)
    ink = 0
    for y in range(height):
        start = y * (stride + 1)
        mode, row = raw[start], bytearray(raw[start + 1:start + 1 + stride])
        for x in range(stride):
            left = row[x - 1] if x else 0
            above = previous[x]
            upper_left = previous[x - 1] if x else 0
            if mode == 1:
                row[x] = (row[x] + left) & 255
            elif mode == 2:
                row[x] = (row[x] + above) & 255
            elif mode == 3:
                row[x] = (row[x] + ((left + above) // 2)) & 255
            elif mode == 4:
                p = left + above - upper_left
                distances = (abs(p - left), abs(p - above), abs(p - upper_left))
                predictor = (left, above, upper_left)[distances.index(min(distances))]
                row[x] = (row[x] + predictor) & 255
            elif mode != 0:
                raise ValueError(f"unsupported PNG row filter {mode}")
            ink += row[x] != 0
        previous = row
    if not ink:
        raise ValueError("decoded PNG contains no non-empty pixels")
    return width, height, ink


def parse_js_dict(body_text):
    # Matches "key": "value" where value can have escaped quotes
    # Regex: "([^"]+)"\s*:\s*"((?:[^"\\]|\\.)*)"
    entries = re.findall(r'"([^"]+)"\s*:\s*"((?:[^"\\]|\\.)*)"', body_text)
    # Unescape \" to " and \\ to \
    result = {}
    for k, v in entries:
        val = v.replace('\\"', '"').replace('\\\\', '\\')
        result[k] = val
    return result

def main():
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    if hasattr(sys.stderr, "reconfigure"):
        sys.stderr.reconfigure(encoding="utf-8", errors="replace")
    repo_root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    os.chdir(repo_root)

    print("=== Testing RinCast i18n & Charset Integrity ===")
    errors = []

    # ---------------- 1. PC i18n.js ----------------
    pc_path = os.path.join(repo_root, "pc", "streamer", "ui", "i18n.js")
    with open(pc_path, "r", encoding="utf-8") as f:
        pc_text = strip_comments(f.read())

    langs = ["en", "zh-CN", "zh-TW", "de", "es", "fr", "ja"]
    pc_tables = {}
    for lang in langs:
        pat = r'(?:^|\n)\s*(?:["\']?' + re.escape(lang) + r'["\']?)\s*:\s*\{([\s\S]*?)(?:\n\s*\},?\n)'
        m = re.search(pat, pc_text)
        if not m:
            errors.append(f"PC i18n.js: language block '{lang}' not found")
            continue
        pc_tables[lang] = parse_js_dict(m.group(1))

    if "en" in pc_tables:
        en_keys = set(pc_tables["en"].keys())
        print(f"PC i18n.js 'en' key count: {len(en_keys)}")

        for lang in langs:
            if lang == "en":
                continue
            cur_keys = set(pc_tables.get(lang, {}).keys())
            missing = en_keys - cur_keys
            extra = cur_keys - en_keys
            if missing:
                errors.append(f"PC i18n.js: '{lang}' is missing {len(missing)} keys: {sorted(list(missing))}")
            if extra:
                errors.append(f"PC i18n.js: '{lang}' has {len(extra)} extra keys: {sorted(list(extra))}")

            # Check placeholders
            for k in en_keys:
                if k in pc_tables[lang]:
                    en_val = pc_tables["en"][k]
                    cur_val = pc_tables[lang][k]
                    en_placeholders = sorted(re.findall(r'\{[a-zA-Z0-9_]+\}', en_val))
                    cur_placeholders = sorted(re.findall(r'\{[a-zA-Z0-9_]+\}', cur_val))
                    if en_placeholders != cur_placeholders:
                        errors.append(f"PC i18n.js: placeholder mismatch in key '{k}' for lang '{lang}': expected {en_placeholders}, got {cur_placeholders}")

            # Check "Quest" occurrences
            for k, val in pc_tables[lang].items():
                if k.startswith("device.quest"):
                    continue
                if "Quest" in val:
                    errors.append(f"PC i18n.js: found 'Quest' in key '{k}' for lang '{lang}': '{val}'")

    # ---------------- 2. Headset strings.cpp ----------------
    hmd_path = os.path.join(repo_root, "headset", "app", "src", "main", "cpp", "app", "strings.cpp")
    with open(hmd_path, "r", encoding="utf-8") as f:
        hmd_text = strip_comments(f.read())

    hmd_tables = {}
    hmd_langs = ["kEn", "kZhCN", "kZhTW", "kDe", "kEs", "kFr", "kJa"]
    for lang in hmd_langs:
        pat = r'const Entry ' + re.escape(lang) + r'\[\]\s*=\s*\{([\s\S]*?)\};'
        m = re.search(pat, hmd_text)
        if not m:
            errors.append(f"Headset strings.cpp: table '{lang}' not found")
            continue
        entries = re.findall(r'\{"([^"]+)",\s*"((?:[^"\\]|\\.)*)"\}', m.group(1))
        hmd_tables[lang] = {k: v.replace('\\"', '"').replace('\\\\', '\\') for k, v in entries}

    if "kEn" in hmd_tables:
        ken_keys = set(hmd_tables["kEn"].keys())
        print(f"Headset strings.cpp 'kEn' key count: {len(ken_keys)}")

        for lang in hmd_langs:
            if lang == "kEn":
                continue
            cur_keys = set(hmd_tables.get(lang, {}).keys())
            missing = ken_keys - cur_keys
            extra = cur_keys - ken_keys
            if missing:
                errors.append(f"Headset strings.cpp: '{lang}' is missing {len(missing)} keys: {sorted(list(missing))}")
            if extra:
                errors.append(f"Headset strings.cpp: '{lang}' has {len(extra)} extra keys: {sorted(list(extra))}")

            # Check placeholders
            for k in ken_keys:
                if k in hmd_tables[lang]:
                    en_val = hmd_tables["kEn"][k]
                    cur_val = hmd_tables[lang][k]
                    en_placeholders = sorted(re.findall(r'\{[a-zA-Z0-9_]+\}', en_val))
                    cur_placeholders = sorted(re.findall(r'\{[a-zA-Z0-9_]+\}', cur_val))
                    if en_placeholders != cur_placeholders:
                        errors.append(f"Headset strings.cpp: placeholder mismatch in key '{k}' for lang '{lang}': expected {en_placeholders}, got {cur_placeholders}")

    # ---------------- 3. Headset charset.txt ----------------
    charset_path = os.path.join(repo_root, "headset", "app", "src", "main", "assets", "ui", "charset.txt")
    with open(charset_path, "r", encoding="utf-8") as f:
        charset_chars = set(f.read())

    all_hmd_non_ascii = set()
    for lang, table in hmd_tables.items():
        for k, val in table.items():
            for c in val:
                if ord(c) > 127:
                    all_hmd_non_ascii.add(c)

    charset_missing = all_hmd_non_ascii - charset_chars
    print(f"Total non-ASCII characters in strings.cpp: {len(all_hmd_non_ascii)}")
    print(f"Total characters in charset.txt: {len(charset_chars)}")
    if charset_missing:
        errors.append(f"Headset charset.txt: missing {len(charset_missing)} characters: {sorted(list(charset_missing))}")
    else:
        print("Headset charset coverage: 100% (0 missing)")

    # ---------------- 4. Baked SDF atlas coverage (text.json) ----------------
    # charset.txt having a character is not enough: the baked atlas must contain it too,
    # or the VR UI renders '?' (the on-device ??清晰度 incident of 2026-11-28).
    atlas_path = os.path.join(repo_root, "headset", "app", "src", "main", "assets", "ui", "text.json")
    try:
        with open(atlas_path, "r", encoding="utf-8") as f:
            atlas_codepoints = set(json.load(f).get("glyphs", {}).keys())
        atlas_missing = {c for c in all_hmd_non_ascii if str(ord(c)) not in atlas_codepoints}
        print(f"Total glyphs in baked text.json: {len(atlas_codepoints)}")
        if atlas_missing:
            errors.append(
                f"Headset text.json: {len(atlas_missing)} non-ASCII character(s) missing from the baked atlas "
                f"(charset.txt has them but the atlas is stale - re-run tools/assetbaker): "
                + " ".join(f"{c}(U+{ord(c):04X})" for c in sorted(atlas_missing, key=ord))
            )
        else:
            print("Baked atlas coverage: 100% of strings.cpp non-ASCII baked")
    except (json.JSONDecodeError, OSError) as e:
        errors.append(f"Headset text.json: unreadable ({e}) - re-run tools/assetbaker")

    png_path = os.path.join(repo_root, "headset", "app", "src", "main", "assets", "ui", "text.png")
    try:
        with open(png_path, "rb") as f:
            width, height, ink = decode_grayscale_png(f.read())
        if width <= 0 or height <= 0 or ink <= 0:
            errors.append("Headset text.png: expected positive dimensions and non-empty pixels")
        print(f"Headset text.png: {width}x{height}, {ink} non-empty grayscale pixels")
    except (OSError, ValueError, zlib.error, struct.error) as e:
        errors.append(f"Headset text.png: invalid or unreadable ({e}) - re-run tools/assetbaker")

    # ---------------- 5. Mojibake guard (lost-encoding detector) ----------------
    # Translated strings must never carry U+FFFD or runs of literal '?' - both are what a
    # lost-UTF-8 write looks like (the i18n.js recordLogs incident of 2026-11-28).
    def mojibake_problems(table, origin):
        found = []
        for k, val in table.items():
            if not any(ord(c) > 127 for c in val):
                continue  # pure-ASCII (English) strings cannot be mojibake
            if "\ufffd" in val:
                found.append(f"{origin} '{k}': contains U+FFFD replacement character: '{val}'")
            elif re.search(r"\?{2,}", val):
                found.append(f"{origin} '{k}': contains consecutive '??' (likely lost encoding): '{val}'")
        return found

    for lang, table in pc_tables.items():
        if lang != "en":
            errors += mojibake_problems(table, f"PC i18n.js '{lang}'")
    for lang, table in hmd_tables.items():
        if lang != "kEn":
            errors += mojibake_problems(table, f"Headset strings.cpp '{lang}'")

    # ---------------- 6. Keyboard face selection vs atlas coverage ----------------
    # The keyboard's own atlas (Face::Keys -> assets/keyboard/text.json) has NO fallback:
    # Font::Glyph in ui_renderer.cpp returns nullptr for a character Keys is missing, so a
    # translated label drawn with the wrong face renders as blank space on the headset (the r33
    # P1: the emoji tabs' empty-state rows and the skin-tone tooltip vanished in zh/ja). Which
    # face each draw path picks is DERIVED from the sources below - if the selection code moves
    # or changes shape this test fails loudly instead of trusting a hardcoded face name.
    gfx_dir = os.path.join(repo_root, "headset", "app", "src", "main", "cpp")
    with open(os.path.join(gfx_dir, "gfx", "ui_renderer.h"), "r", encoding="utf-8") as f:
        face_idx = dict(re.findall(r"(\w+)\s*=\s*(\d+)", re.search(r"enum class Face \{([^}]*)\}", f.read()).group(1)))
    with open(os.path.join(gfx_dir, "gfx", "ui_renderer.cpp"), "r", encoding="utf-8") as f:
        uir_src = f.read()
    # Face index -> atlas json path, from the glyph-slot assignments that follow each ReadText.
    slot_path = {}
    for m in re.finditer(r'ReadText\("([^"]+text\.json)"\)', uir_src):
        tail = uir_src[m.end():]
        nxt = re.search(r'ReadText\("[^"]+\.json"\)', tail)
        if nxt:
            tail = tail[:nxt.start()]
        for slot in set(re.findall(r"m_glyphs\[(\d)\]", tail)):
            if slot in slot_path and slot_path[slot] != m.group(1):
                errors.append(f"ui_renderer.cpp: glyph slot {slot} fed by two atlases ({slot_path[slot]}, {m.group(1)})")
            slot_path[slot] = m.group(1)

    def atlas_codepoints(rel_asset_path):
        with open(os.path.join(repo_root, "headset", "app", "src", "main", "assets", rel_asset_path),
                  "r", encoding="utf-8") as f:
            return set(json.load(f).get("glyphs", {}).keys())

    face_atlas = {}
    for name, idx in face_idx.items():
        if idx not in slot_path:
            errors.append(f"ui_renderer: face '{name}' (index {idx}) has no derivable atlas path - re-check the loader")
        else:
            face_atlas[name] = atlas_codepoints(slot_path[idx])

    with open(os.path.join(gfx_dir, "keyboard", "keyboard.cpp"), "r", encoding="utf-8") as f:
        kb_src = f.read()
    with open(os.path.join(gfx_dir, "keyboard", "kb_layout.cpp"), "r", encoding="utf-8") as f:
        kbl_src = f.read()

    def uncovered(keys, faces, origin):
        for key in sorted(keys):
            for face in faces:
                cps = face_atlas.get(face)
                if cps is None:
                    continue  # already reported above
                for lang, table in hmd_tables.items():
                    if key not in table:
                        continue  # key-set mismatch already reported in section 2
                    missing = {c for c in table[key] if ord(c) > 32 and str(ord(c)) not in cps}
                    if missing:
                        errors.append(
                            f"{origin}: '{key}' ({lang}) has {len(missing)} character(s) missing from Face::{face}'s "
                            f"atlas {slot_path.get(face_idx.get(face), '?')} - it renders blank on the headset: "
                            + " ".join(f"{c}(U+{ord(c):04X})" for c in sorted(missing, key=ord)))

    # Bar labels: k.bar keys draw with (uiFace ? A : B). The emoji empty-state rows must set uiFace,
    # so their localized sentences resolve to the UI atlas; without it they would draw with B.
    bar_sel = re.search(r"const Face labelFace = k\.uiFace \? Face::(\w+) : Face::(\w+);", kb_src)
    if not bar_sel:
        errors.append("keyboard.cpp: bar labelFace selection not found - the face contract changed shape")
    else:
        msg_lam = re.search(r"auto message = \[&\]\(const char\* text\) \{([\s\S]*?)\};", kbl_src)
        msg_keys = set(re.findall(r'message\(Tr\("([^"]+)"\)\)', kbl_src))
        if not msg_lam or not msg_keys:
            errors.append("kb_layout.cpp: emoji empty-state message() not found - the face contract changed shape")
        elif not re.search(r"\.uiFace\s*=\s*true", msg_lam.group(1)):
            errors.append(
                "kb_layout.cpp: message() rows are localized sentences but do not set uiFace=true; "
                f"they would draw with Face::{bar_sel.group(2)}, whose atlas has no CJK fallback")
        else:
            uncovered(msg_keys, [bar_sel.group(1)], "kb_layout message bar label")
            print(f"Keyboard bar-label face: uiFace -> Face::{bar_sel.group(1)}; "
                  f"{len(msg_keys)} message key(s) covered 100% in 7 languages")

    # Tooltips: k.tip text is drawn with tipFace. Any conditional here reintroduces the r33 bug for
    # whichever branch a non-bar key hits, so every selectable face must cover every kb.tip.* value.
    tip_sel = re.search(r"const Face tipFace = ([^;]+);", kb_src)
    if not tip_sel:
        errors.append("keyboard.cpp: tooltip tipFace selection not found - the face contract changed shape")
    else:
        tip_expr = tip_sel.group(1).strip()
        simple = re.fullmatch(r"Face::(\w+)", tip_expr)
        if simple:
            tip_faces = [simple.group(1)]
        else:
            ternary = re.search(r"\?\s*Face::(\w+)\s*:\s*Face::(\w+)", tip_expr)
            if not ternary:
                errors.append(f"keyboard.cpp: unrecognizable tipFace expression '{tip_expr}'")
                tip_faces = []
            else:
                tip_faces = [ternary.group(1), ternary.group(2)]
        uncovered({k for k in hmd_tables.get("kEn", {}) if k.startswith("kb.tip.")}, tip_faces, "kb.tip tooltip")
        print(f"Keyboard tooltip face: {tip_expr}; all kb.tip.* keys covered 100% in {len(tip_faces)} selectable face(s)")

    # ---------------- Report ----------------
    if errors:
        print(f"\nFAILED with {len(errors)} error(s):")
        for err in errors:
            print("  -", err)
        sys.exit(1)
    else:
        print("\nSUCCESS: All i18n tables are 100% complete, placeholders match, zero Quest hardcoding, and charset coverage is 100%!")
        sys.exit(0)

if __name__ == "__main__":
    main()
