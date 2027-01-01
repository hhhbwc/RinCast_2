#include "kb_layout.h"

#include <algorithm>
#include <mutex>
#include <numeric>
#include <stdexcept>

#include "app/strings.h"
#include "nlohmann/json.hpp"
#include "platform/assets.h"
#include "rc/platform.h"

// Every keycap label below is upstream BetterFrame's English, verbatim, and none of it goes
// through rv::Tr(): "Enter", "Shift", "Tab", "Favorites", "Skin tone", and so on. That is
// deliberate. A keycap label doubles as the text the keyboard's own atlas is baked from --
// tools/keyboard-assets/export.py notes the same literals into charset.txt -- so translating a
// label without re-baking assets/keyboard/text.png would blank the keycap: ui_renderer.cpp
// returns no glyph at all for a character the Keys face is missing.
//
// The localized labels are the exception, and there are exactly two kinds of them. The top bar's
// tooltips go through Tr() at the end of BarItems below. The emoji tabs' empty-state rows go
// through Tr() in EmojiRows' message() lambda; they are bars, not keycaps, and both carry
// kb.tip.* keys and are marked so they draw with the UI's face instead of the keyboard's atlas.
// Neither kind is baked into the keyboard's atlas: the UI's own face (Face::Medium), whose atlas
// assets/ui/text.png covers all seven of strings.cpp's tables, draws them. Their keys are
// kb.tip.*, and the two entries tools/test-headset-layer-contracts.py pins verbatim keep
// BetterFrame's English in the initializer and pick up the translation in that same pass (see the
// comment there). What decides the face for each is keyboard.cpp: tooltips unconditionally, bars
// by Key::uiFace -- and tools/test-i18n-integrity.py asserts the chosen face's atlas really covers
// every character of every translation, so a kb.tip.* string can never render blank again.
//
// Localizing a keycap label still means one change that does all four: add kb.* keys to all seven
// tables in headset/app/src/main/cpp/app/strings.cpp, route the labels through Tr(), add the
// translated labels to export.py's note([...]) list and re-run tools/keyboard-assets/build.sh, and
// update the assertions in tools/test-headset-layer-contracts.py that pin BarItems' exact text
// (check_keyboard_round8_fixes and check_keyboard_ime_badge).

namespace rv::kb {

using json = nlohmann::ordered_json;  // (the accent sets' order matters: the key shows the next one's first letter)

namespace {

// Bytes in the UTF-8 sequence starting at s[i], clamped to what is actually there. Chars() and
// Length() both step with this, so they cannot disagree -- the old Length() counted
// non-continuation bytes instead, which skipped a lone 0x80..0xBF that Chars() emitted as a
// character of its own.
size_t SeqLen(const std::string& s, size_t i) {
    const unsigned char b = static_cast<unsigned char>(s[i]);
    const size_t n = b < 0x80 ? 1 : (b >> 5) == 6 ? 2 : (b >> 4) == 14 ? 3 : (b >> 3) == 30 ? 4 : 1;
    return std::min(n, s.size() - i);
}

}  // namespace

std::vector<std::string> Chars(const std::string& s) {
    std::vector<std::string> out;
    for (size_t i = 0; i < s.size();) {
        const size_t step = SeqLen(s, i);
        out.push_back(s.substr(i, step));
        i += step;
    }
    return out;
}

size_t Length(const std::string& s) {
    size_t n = 0;
    for (size_t i = 0; i < s.size(); i += SeqLen(s, i)) n++;
    return n;
}

namespace {

// BetterFrame's K() and its little helpers
Key K(const std::string& label, float w = 1) {
    Key k;
    k.label = label;
    k.w = w;
    return k;
}
Key Mod(const std::string& label, float w, const std::string& act, bool center = false) {
    Key k = K(label, w);
    k.mod = true;
    k.act = act;
    k.center = center;
    return k;
}
Key Icon(float w, const std::string& act, const std::string& icon) {
    Key k = Mod("", w, act);
    k.icon = icon;
    return k;
}
Key Spacer(float w) {
    Key k = K("", w);
    k.spacer = true;
    return k;
}
Key Space(float w) {
    Key k = K("", w);
    k.act = "space";
    return k;
}
Key Enter(float w, bool tall = false, bool center = false) {
    Key k = K("Enter", w);
    k.go = true;
    k.act = "enter";
    k.tall = tall;
    k.center = center;
    return k;
}
Key Letter(const std::string& c) {
    Key k = K(c);
    k.ch = c;
    return k;
}
Key Sym(const Pair& p, float w = 1) {
    Key k = K(p[0], w);
    k.sym = p;
    return k;
}
Row Syms(const std::vector<Pair>& pairs, float w = 1) {
    Row r;
    for (const Pair& p : pairs) r.push_back(Sym(p, w));
    return r;
}
Row Ins(const std::vector<std::string>& list, float w) {
    Row r;
    for (const std::string& c : list) {
        Key k = K(c, w);
        k.ins = c;
        r.push_back(k);
    }
    return r;
}
Row Digits(float w = 1) {
    return Ins({"1", "2", "3", "4", "5", "6", "7", "8", "9", "0"}, w);
}
Row LKeys(const LetterRow& row) {
    Row r;
    for (const RowItem& c : row) r.push_back(c.pair ? Sym(*c.pair) : Letter(c.c));
    return r;
}
float Sum(const Row& r) {
    float s = 0;
    for (const Key& k : r) s += k.w;
    return s;
}
// Two rows end to end. A named function rather than an operator+: a non-member operator+ for
// std::vector<Key> sits in Key's ADL set, so any generic or template code in this TU that added
// two std::vector<Key> would pick it up without asking for it.
Row Concat(Row a, const Row& b) {
    a.insert(a.end(), b.begin(), b.end());
    return a;
}

// Makes a row exactly U key widths wide: stretches Space / Enter / Back / Shift, or shrinks every key.
Row& Fit(Row& row, float U) {
    const float w = Sum(row);
    if (w < U - 1e-6f) {
        Key* flex = nullptr;
        for (Key& k : row)
            if (k.act == "space") { flex = &k; break; }
        if (!flex)
            for (auto it = row.rbegin(); it != row.rend(); ++it)
                if (it->act == "enter" || it->act == "shift" || it->act == "back" || it->act == "del") { flex = &*it; break; }
        if (!flex)
            for (Key& k : row)
                if (k.act == "tab" || k.act == "caps") { flex = &k; break; }
        if (flex) flex->w += U - w;  // (rows of plain letters just stay centred)
    } else if (w > U + 1e-6f) {
        for (Key& k : row) k.w *= U / w;
    }
    return row;
}

std::optional<Pair> ReadPair(const json& j) {
    if (!j.is_array() || j.size() != 2 || !j[0].is_string() || !j[1].is_string()) return std::nullopt;
    return Pair{j[0].get<std::string>(), j[1].get<std::string>()};
}
Pair RequirePair(const json& j, const char* field) {
    auto p = ReadPair(j);
    if (!p) throw std::runtime_error(std::string("invalid pair for ") + field);
    return *p;
}
std::optional<std::vector<Pair>> ReadPairs(const json& j) {
    if (!j.is_array()) return std::nullopt;
    std::vector<Pair> out;
    out.reserve(j.size());
    for (const auto& p : j) {
        auto pair = ReadPair(p);
        if (!pair) return std::nullopt;
        out.push_back(std::move(*pair));
    }
    return out;
}
std::vector<Pair> RequirePairs(const json& j, const char* field) {
    auto ps = ReadPairs(j);
    if (!ps) throw std::runtime_error(std::string("invalid pair list for ") + field);
    return *ps;
}
LetterRow ReadRow(const json& j) {
    LetterRow r;
    if (j.is_string()) {
        for (const std::string& c : Chars(j.get<std::string>())) r.push_back({c, std::nullopt});
    } else if (j.is_array()) {
        for (const auto& c : j) {
            if (c.is_string()) r.push_back({c.get<std::string>(), std::nullopt});
            else r.push_back({"", RequirePair(c, "rows[]")});
        }
    } else {
        throw std::runtime_error("invalid row entry");
    }
    return r;
}
std::map<std::string, std::string> ReadMap(const json& j) {
    std::map<std::string, std::string> m;
    if (j.is_object())
        for (auto& [k, v] : j.items())
            if (v.is_string()) m[k] = v.get<std::string>();
    return m;
}
bool RowHasPair(const LetterRow& r, const Pair& p) {
    for (const RowItem& c : r)
        if (c.pair && *c.pair == p) return true;
    return false;
}

}  // namespace

Data& Data::Get() {
    static Data d;
    return d;
}

bool Data::Load(const Assets& assets) {
    // Data::Get() is thread-safe (a magic static); the load behind it was not. Two callers
    // arriving together would each json::parse the ~1 MB asset and one would run clearAll() over
    // 30 members underneath the other. There is one caller today (keyboard.cpp's init), but
    // nothing here should depend on that. A mutex rather than std::call_once so that a failed
    // load can still be retried by a later call.
    static std::mutex loadLock;
    const std::lock_guard<std::mutex> lock(loadLock);
    if (!m_langs.empty()) return true;  // (once, only set after full load succeeds)
    return LoadImpl(assets);
}

bool Data::LoadImpl(const Assets& assets) {
    auto clearAll = [&] {
        m_langs.clear();
        m_byCode.clear();
        m_groups.clear();
        m_formats.clear();
        m_formatOrder.clear();
        m_ansi.clear();
        m_isoKeys.clear();
        m_topFill.clear();
        m_kanaRows.clear();
        m_flick.clear();
        m_dakuten.clear();
        m_small.clear();
        m_flickMod.clear();
        m_romaji.clear();
        m_jaPunct.clear();
        m_koShift.clear();
        m_romajiHint.clear();
        m_types.clear();
        m_fn.clear();
        m_hangul = {};
        m_viTones.clear();
        m_viVowels.clear();
        m_themes.clear();
        m_themeOrder.clear();
        m_emojiCats.clear();
        m_toned.clear();
        m_upper.clear();
        m_lower.clear();
        m_base.clear();
        m_marks.clear();
        m_alpha.clear();
        m_digit.clear();
        pitchMinimal = kPitchMinimalDefault;
        pitchFull = kPitchFullDefault;
        pitchAdvanced = kPitchAdvancedDefault;
        scale = kScaleDefault;
        distance = kDistanceDefault;
        drop = kDropDefault;
        tilt = kTiltDefault;
    };
    try {
        const json d = json::parse(assets.ReadText("keyboard/data.json"));
        const auto& langs = d.at("langs");
        if (!langs.is_array() || langs.empty()) {
            throw std::runtime_error("langs must be a non-empty array");
        }
        for (const auto& l : langs) {
            Lang L;
            L.code = l.at("code");
            L.name = l.at("name");
            L.currency = l.at("currency");
            L.space = l.value("space", "");
            L.ime = l.at("ime").is_string() ? l.at("ime").get<std::string>() : "";
            L.labels = l.at("labels").is_string() ? l.at("labels").get<std::string>() : "";
            L.fmtname = l.at("fmtname").is_string() ? l.at("fmtname").get<std::string>() : "";
            L.native = l.at("native");
            L.pick = RequirePair(l.at("pick"), "langs[].pick");
            const auto& langRows = l.at("rows");
            if (!langRows.is_array()) throw std::runtime_error("langs[].rows must be an array");
            for (const auto& r : langRows) L.rows.push_back(ReadRow(r));
            const auto& layers = l.at("layers");
            if (!layers.is_array()) throw std::runtime_error("langs[].layers must be an array");
            for (const auto& layer : layers) {
                L.layers.push_back(ReadMap(layer));
                std::string sample;
                if (layer.is_object() && !layer.empty() && layer.begin().value().is_string()) {
                    sample = layer.begin().value().get<std::string>();
                }
                L.layerSample.push_back(std::move(sample));
            }
            if (l.contains("extra") && !l["extra"].is_null()) L.extra = RequirePairs(l["extra"], "langs[].extra");
            L.numrow = ReadPairs(l.at("numrow"));
            L.after0 = ReadPairs(l.at("after0"));
            L.punct = ReadPairs(l.at("punct"));
            L.mini = ReadPairs(l.at("mini"));
            L.topleft = ReadPair(l.at("topleft"));
            L.shift = ReadMap(l.at("shift"));
            L.caseMap = ReadMap(l.at("case"));
            L.romaji = l.value("romaji", false);
            L.kana = l.value("kana", false);
            L.flick = l.value("flick", false);
            L.rtl = l.value("rtl", false);
            L.reformat = l.value("reformat", false);
            if ((!L.kana && !L.flick && L.rows.size() < 3) || (L.reformat && L.rows.size() < 3)) {
                throw std::runtime_error("langs[].rows must have at least 3 rows for " + L.code);
            }
            // Overwriting would leave the earlier language unreachable through Language() and
            // HasLang() while it still occupied a slot, and every group naming it would quietly
            // resolve to the later one. The checks either side of this all throw; so does this.
            if (!m_byCode.emplace(L.code, m_langs.size()).second) {
                throw std::runtime_error("duplicate language code " + L.code);
            }
            m_langs.push_back(std::move(L));
        }
        const auto& groups = d.at("groups");
        if (!groups.is_array()) throw std::runtime_error("groups must be an array");
        for (const auto& g : groups) {
            if (!g.is_array() || g.size() < 3 || !g[0].is_string() || !g[1].is_string() || !g[2].is_array()) {
                throw std::runtime_error("invalid groups entry");
            }
            auto codes = g[2].get<std::vector<std::string>>();
            if (codes.empty()) throw std::runtime_error("groups entry must have at least one language code");
            m_groups.push_back({g[0].get<std::string>(), g[1].get<std::string>(), std::move(codes)});
        }
        const auto& formats = d.at("formats");
        if (!formats.is_object()) throw std::runtime_error("formats must be an object");
        for (auto& [k, v] : formats.items()) {
            if (!v.is_array() || v.size() < 2 || !v[0].is_string() || !v[1].is_array() || v[1].size() < 3) {
                throw std::runtime_error("invalid formats entry for " + k);
            }
            std::vector<LetterRow> rows;
            for (const auto& r : v[1]) rows.push_back(ReadRow(r));
            m_formats[k] = {v[0].get<std::string>(), std::move(rows)};
        }
        m_formatOrder = d.at("format_order").get<std::vector<std::string>>();
        for (const auto& c : d.at("ansi")) m_ansi.insert(c.get<std::string>());
        for (auto& [k, v] : d.at("iso_keys").items()) {
            if (!v.is_array() || v.size() < 2) throw std::runtime_error("invalid iso_keys entry for " + k);
            m_isoKeys[k] = {ReadPair(v[0]), RequirePair(v[1], "iso_keys[1]")};
        }
        for (auto& [k, v] : d.at("top_fill").items()) m_topFill[k] = RequirePairs(v, "top_fill");
        m_kanaRows = d.at("kana_rows").get<std::vector<std::string>>();
        if (m_kanaRows.size() < 5) {
            throw std::runtime_error("kana_rows must have at least 5 rows");
        }
        const auto& flick = d.at("flick");
        if (!flick.is_array()) throw std::runtime_error("flick must be an array");
        for (const auto& r : flick) {
            if (!r.is_array()) throw std::runtime_error("invalid flick row");
            std::vector<std::optional<std::string>> row;
            for (const auto& f : r) {
                if (f.is_string()) {
                    const std::string s = f.get<std::string>();
                    if (s.empty()) throw std::runtime_error("empty flick entry");
                    row.push_back(s);
                } else {
                    row.push_back(std::nullopt);
                }
            }
            m_flick.push_back(std::move(row));
        }
        m_dakuten = ReadMap(d.at("dakuten"));
        m_small = ReadMap(d.at("small"));
        m_flickMod = ReadMap(d.at("flick_mod"));
        m_romaji = ReadMap(d.at("romaji"));
        m_jaPunct = ReadMap(d.at("ja_punct"));
        m_koShift = ReadMap(d.at("ko_shift"));
        m_romajiHint = ReadMap(d.at("romaji_hint"));
        m_types = ReadMap(d.at("types"));
        m_fn = ReadMap(d.at("fn"));
        const auto& h = d.at("hangul");
        m_hangul.cho = Chars(h.at("cho").get<std::string>());
        m_hangul.jung = Chars(h.at("jung").get<std::string>());
        m_hangul.jong = h.at("jong").get<std::vector<std::string>>();
        m_hangul.vv = ReadMap(h.at("vv"));
        m_hangul.cc = ReadMap(h.at("cc"));
        for (auto& [v, tones] : d.at("vi_tones").items()) m_viTones[v] = ReadMap(tones);
        m_viVowels = d.at("vi_vowels");
        const auto& themes = d.at("themes");
        if (!themes.is_object()) throw std::runtime_error("themes must be an object");
        for (auto& [name, colors] : themes.items()) {
            if (!colors.is_object()) throw std::runtime_error("invalid theme entry for " + name);
            for (auto& [k, v] : colors.items()) {
                if (!v.is_array() || v.size() < 3 || !v[0].is_number() || !v[1].is_number() || !v[2].is_number() ||
                    (v.size() > 3 && !v[3].is_number())) {
                    throw std::runtime_error("invalid theme color for " + name + "." + k);
                }
                m_themes[name][k] = {v[0].get<int>(), v[1].get<int>(), v[2].get<int>(),
                                     v.size() > 3 ? v[3].get<int>() : 255};
            }
        }
        if (m_themes.find("steam") == m_themes.end()) {
            throw std::runtime_error("missing required default theme 'steam'");
        }
        m_themeOrder = d.at("theme_order").get<std::vector<std::string>>();
        const auto& emojiCats = d.at("emoji").at("cats");
        if (!emojiCats.is_array()) throw std::runtime_error("emoji.cats must be an array");
        for (const auto& c : emojiCats) {
            if (!c.is_array() || c.size() < 3 || !c[0].is_string() || !c[1].is_string() || !c[2].is_array()) {
                throw std::runtime_error("invalid emoji.cats entry");
            }
            m_emojiCats.push_back({c[0].get<std::string>(), c[1].get<std::string>(), c[2].get<std::vector<std::string>>()});
        }
        for (auto& [k, v] : d.at("emoji").at("toned").items()) m_toned[k] = v.get<std::vector<std::string>>();
        const auto& ch = d.at("chars");
        m_upper = ReadMap(ch.at("upper"));
        m_lower = ReadMap(ch.at("lower"));
        m_base = ReadMap(ch.at("base"));
        for (const auto& c : ch.at("marks")) m_marks.insert(c.get<std::string>());
        for (const std::string& c : Chars(ch.at("alpha").get<std::string>())) m_alpha.insert(c);
        for (const std::string& c : Chars(ch.at("digit").get<std::string>())) m_digit.insert(c);
        const auto& def = d.at("defaults");
        if (!def.is_object()) throw std::runtime_error("defaults must be an object");
        auto requirePitch = [&](const char* key) -> const json& {
            const auto& p = def.at(key);
            if (!p.is_array() || p.size() < 2 || !p[0].is_number() || !p[1].is_number()) {
                throw std::runtime_error(std::string("invalid defaults.") + key);
            }
            return p;
        };
        const auto& pm = requirePitch("pitch_minimal");
        const auto& pf = requirePitch("pitch_full");
        const auto& pa = requirePitch("pitch_advanced");
        // Locals first, committed after the last def.at() has succeeded: a data.json with a valid
        // pitch_* but no "scale" must not leave the singleton half-updated.
        const std::array<float, 2> nextPitchMinimal{pm[0].get<float>(), pm[1].get<float>()};
        const std::array<float, 2> nextPitchFull{pf[0].get<float>(), pf[1].get<float>()};
        const std::array<float, 2> nextPitchAdvanced{pa[0].get<float>(), pa[1].get<float>()};
        const float nextScale = def.at("scale"), nextDistance = def.at("distance");
        const float nextDrop = def.at("drop"), nextTilt = def.at("tilt");
        pitchMinimal = nextPitchMinimal;
        pitchFull = nextPitchFull;
        pitchAdvanced = nextPitchAdvanced;
        scale = nextScale;
        distance = nextDistance;
        drop = nextDrop;
        tilt = nextTilt;
    } catch (const std::exception& e) {
        clearAll();
        RC_LOGE("Keyboard: data.json: %s", e.what());
        return false;
    } catch (...) {
        clearAll();
        RC_LOGE("Keyboard: data.json: unknown error");
        return false;
    }
    if (m_langs.empty()) {
        clearAll();
        return false;
    }
    RC_LOGI("Keyboard: %zu languages", m_langs.size());
    return true;
}

const Lang& Data::Language(const std::string& code) const {
    static const Lang none;
    if (m_langs.empty()) return none;  // (its data didn't load)
    auto it = m_byCode.find(code);
    return m_langs[it == m_byCode.end() ? 0 : it->second];
}

std::string Data::FormatName(const std::string& fmt) const {
    auto it = m_formats.find(fmt);
    return it == m_formats.end() ? fmt : it->second.first;
}

// ---- characters ----------------------------------------------------------------------

std::string Data::Upper(const std::string& c, const Lang& lang) const {
    if (auto it = lang.caseMap.find(c); it != lang.caseMap.end()) return it->second;
    const auto cs = Chars(c);
    if (cs.size() != 1) return c;  // (Python: never one letter into two, and a word's upper() is longer than 1)
    // Hiragana become katakana
    if (c.size() == 3 && static_cast<unsigned char>(c[0]) == 0xE3 &&
        (static_cast<unsigned char>(c[1]) & 0xC0) == 0x80 &&
        (static_cast<unsigned char>(c[2]) & 0xC0) == 0x80) {
        const uint32_t cp = ((uint32_t(c[0]) & 0x0Fu) << 12) | ((uint32_t(c[1]) & 0x3Fu) << 6) | (uint32_t(c[2]) & 0x3Fu);
        if (cp >= 0x3041 && cp <= 0x3096) {
            const uint32_t k = cp + 0x60;
            return {char(0xE0 | (k >> 12)), char(0x80 | ((k >> 6) & 0x3F)), char(0x80 | (k & 0x3F))};
        }
    }
    if (auto it = m_koShift.find(c); it != m_koShift.end()) return it->second;
    if (auto it = m_upper.find(c); it != m_upper.end()) return it->second;
    return c;
}

std::string Data::Shifted(const std::string& c, const Lang& lang) const {
    auto it = lang.shift.find(c);
    return it != lang.shift.end() && !it->second.empty() ? it->second : Upper(c, lang);
}

std::string Data::UpperWord(const std::string& w, const Lang& lang) const {
    std::string out;
    for (const std::string& c : Chars(w)) out += Upper(c, lang);
    return out;
}

std::string Data::LowerWord(const std::string& w) const {
    std::string out;
    for (const std::string& c : Chars(w)) {
        auto it = m_lower.find(c);
        out += it == m_lower.end() ? c : it->second;
    }
    return out;
}

std::string Data::Show(const std::string& c) const {
    return Chars(c).size() == 1 && m_marks.count(c) ? "◌" + c : c;
}

std::string Data::Types(const std::string& c) const {
    auto it = m_types.find(c);
    return it == m_types.end() ? c : it->second;
}

std::string Data::Base(const std::string& c) const {
    auto it = m_base.find(c);
    return it == m_base.end() ? c : it->second;
}

std::string Data::ViTone(const std::string& vowel, const std::string& tone) const {
    auto it = m_viTones.find(vowel);
    return it == m_viTones.end() ? std::string() : Find(it->second, tone);
}

const std::map<std::string, Data::Rgba>& Data::Theme(const std::string& name) const {
    static const std::map<std::string, Data::Rgba> empty;
    auto it = m_themes.find(name);
    if (it != m_themes.end()) return it->second;
    auto def = m_themes.find("steam");
    if (def != m_themes.end()) return def->second;
    return m_themes.empty() ? empty : m_themes.begin()->second;
}

std::string Data::WithTone(const std::string& e, int tone) const {
    if (tone < 0 || tone >= 5) return e;
    std::string plain = e;
    for (size_t p; (p = plain.find("️")) != std::string::npos;) plain.erase(p, 3);
    auto it = m_toned.find(plain);
    return it == m_toned.end() || int(it->second.size()) <= tone ? e : it->second[tone];
}

// ---- layouts (overlay.py, from _letter_rows on) -------------------------------------------

std::vector<LetterRow> Data::LetterRows(const Lang& lang, const std::string& fmt) const {
    std::vector<LetterRow> rows = lang.rows;
    auto f = m_formats.find(fmt);
    if (f != m_formats.end() && lang.reformat && rows.size() >= 3 && f->second.second.size() >= 3) {
        std::vector<LetterRow> out;
        for (int i = 0; i < 3; i++) {
            LetterRow r = f->second.second[i];
            for (const RowItem& c : rows[i]) {
                const bool latin = !c.pair && c.c.size() == 1 && c.c[0] >= 'a' && c.c[0] <= 'z';
                if (!latin && !(!c.pair && c.c == ";")) r.push_back(c);
            }
            out.push_back(r);
        }
        return out;
    }
    return rows;
}

std::vector<Row> Data::KanaRowsLayout() const {
    std::vector<Row> rows;
    for (const std::string& r : m_kanaRows) {
        Row row;
        for (const std::string& c : Chars(r)) row.push_back(Letter(c));
        rows.push_back(row);
    }
    while (rows.size() < 5) rows.emplace_back();
    rows[0].push_back(Icon(1, "back", "backspace"));
    rows[1].push_back(Mod("゛゜", 1, "dakuten", true));
    rows[2].push_back(Mod("小", 1, "small", true));
    rows[3].push_back(Enter(1));
    rows[4].push_back(Mod("カナ", 1, "shift", true));
    rows.push_back({Mod(".?123", 2, "p123"), Mod("Tab", 1.2f, "tab"), Space(7.8f)});
    return rows;
}

std::vector<Row> Data::FlickRows() const {
    const float side = 2.0f, mid = 7.0f / 3;
    std::vector<Row> rows;
    for (const auto& r : m_flick) {
        Row row;
        for (const auto& f : r) {
            if (!f) {
                row.push_back(Mod("゛゜小", mid, "flickmod", true));
            } else {
                const auto cs = Chars(*f);
                if (cs.empty()) continue;
                Key k = K(cs[0] != "、" ? cs[0] : "、。?!", mid);
                k.isFlick = true;
                k.flick = cs;
                k.center = true;
                row.push_back(k);
            }
        }
        rows.push_back(row);
    }
    const Row left = {Mod("カナ", side, "shift", true), Icon(side, "left", "left"), Mod(".?123", side, "p123"),
                      Icon(side, "emoji", "emoji")};
    const Row right = {Icon(side, "back", "backspace"), Icon(side, "right", "right"), Space(side), Enter(side)};
    std::vector<Row> out;
    for (size_t i = 0; i < rows.size() && i < 4; i++)
        out.push_back(Concat(Concat(Row{left[i]}, rows[i]), Row{right[i]}));
    return out;
}

std::vector<Row> Data::TopRows(const std::optional<std::vector<Pair>>& num, bool euro, const Lang* lang) const {
    const std::vector<Pair> after0 = lang && lang->after0 ? *lang->after0
                                     : euro ? std::vector<Pair>{{"'", "?"}, {"=", "+"}} : std::vector<Pair>{{"-", "_"}, {"=", "+"}};
    const Pair topleft = lang && lang->topleft ? *lang->topleft : Pair{"`", "~"};
    Row f = {Mod("Esc", 1, "esc")};
    for (int n = 1; n <= 12; n++) f.push_back(Mod("F" + std::to_string(n), 1, "f" + std::to_string(n), true));
    f.push_back(Mod("Delete", 2, "del"));
    Row digits = num ? Syms(*num)
                     : Syms({{"1", "!"}, {"2", "@"}, {"3", "#"}, {"4", "$"}, {"5", "%"}, {"6", "^"}, {"7", "&"},
                             {"8", "*"}, {"9", "("}, {"0", ")"}});
    return {f, Concat(Concat(Concat(Syms({topleft}), digits), Syms(after0)),
                      Row{Icon(2, "back", "backspace")})};
}

Row Data::BottomFull(const std::string& bottomrow) const {
    const Row arrows = {Icon(1.1f, "left", "left"), Icon(1.1f, "up", "up"), Icon(1.1f, "down", "down"),
                        Icon(1.1f, "right", "right")};
    if (bottomrow == "laptop")  // like a laptop: Ctrl in the corner, then Fn, Start, Alt
        return Concat(Row{Mod("Ctrl", 1.4f, "ctrl"), Mod("Fn", 1.1f, "fn"), Mod("Start", 1.2f, "start"),
                          Mod("Alt", 1.0f, "alt-mod"), Space(4.9f)},
                      arrows);
    return Concat(Row{Mod(".?123", 1.4f, "p123"), Mod("Fn", 1.0f, "fn"), Mod("Ctrl", 1.1f, "ctrl"),
                      Mod("Start", 1.2f, "start"), Mod("Alt", 1.0f, "alt-mod"), Space(4.9f)},
                  arrows);
}

bool Data::IsIso(const Lang& lang) const { return !m_ansi.count(lang.code) && !lang.kana; }

std::vector<Row> Data::IsoRows(const Lang& lang, const std::vector<LetterRow>& r, const Row& alt, const Row& extra) const {
    if (r.size() < 3) return {};
    std::set<std::string> used;
    for (const auto& row : r)
        for (const RowItem& c : row) used.insert(c.First());
    if (lang.numrow)
        for (const Pair& p : *lang.numrow) used.insert(p[0]);
    if (lang.after0)
        for (const Pair& p : *lang.after0) used.insert(p[0]);
    used.insert(lang.topleft ? (*lang.topleft)[0] : "`");
    std::optional<Pair> iso = Pair{"<", ">"};
    Pair hashk{"\\", "|"};
    if (auto it = m_isoKeys.find(lang.code); it != m_isoKeys.end()) {
        iso = it->second.first;
        hashk = it->second.second;
    }
    const float W = 15.0f, ENTER = 1.25f;
    Row row3 = LKeys(r[0]);
    auto tf = m_topFill.find(lang.code);
    for (const Key& k : Syms(tf != m_topFill.end() ? tf->second : std::vector<Pair>{{"[", "{"}, {"]", "}"}}))
        if (!used.count((*k.sym)[0]) && row3.size() < 12) {
            row3.push_back(k);
            used.insert((*k.sym)[0]);
        }
    Row row4 = LKeys(r[1]);
    const std::vector<Pair> after = r[1].size() > 9 ? std::vector<Pair>{hashk, {";", ":"}, {"'", "\""}}
                                                    : std::vector<Pair>{{";", ":"}, {"'", "\""}, hashk};
    for (const Key& k : Syms(after))
        if (!used.count((*k.sym)[0]) && row4.size() < 12) {
            row4.push_back(k);
            used.insert((*k.sym)[0]);
        }
    // Tab and Caps take up whatever is left, so the tall Enter lines up exactly on both rows
    row3 = Concat(Concat(Row{Mod("Tab", std::max(1.0f, W - ENTER - float(row3.size())), "tab")}, row3),
                  Row{Enter(ENTER, true)});
    row4 = Concat(Concat(Row{Mod("Caps", std::max(1.0f, W - ENTER - float(row4.size())), "caps")}, row4),
                  Row{Spacer(ENTER)});
    const Row lead = !iso || used.count((*iso)[0]) ? Row{} : Syms({*iso});
    Row row5 = Concat(Concat(Concat(Concat(Row{Mod("Shift", 1.25f, "shift")}, lead), LKeys(r[2])), alt), extra);
    const std::vector<Pair> punct = lang.punct && !lang.punct->empty() ? *lang.punct
                                    : lang.code == "en-GB" ? std::vector<Pair>{{",", "<"}, {".", ">"}, {"/", "?"}}
                                                           : std::vector<Pair>{{",", ";"}, {".", ":"}, {"-", "_"}, {"/", "?"}};
    for (const Key& k : Syms(punct)) {
        const std::string& c = (*k.sym)[0];
        bool inRow = false;
        for (const Key& x : row5)
            if (x.sym && (*x.sym)[0] == c) inRow = true;
        if (!used.count(c) && !inRow && Sum(row5) + 1 + 1.25f <= W + 1e-6f) row5.push_back(k);
    }
    row5.push_back(Mod("Shift", std::max(1.25f, W - Sum(row5)), "shift"));
    return {row3, row4, row5};
}

std::vector<Row> Data::LetterRowsLayout(const std::string& layout, const Lang& lang, const std::string& fmt,
                                        const std::string& bottomrow) const {
    if (lang.flick) return FlickRows();
    if (lang.kana) return KanaRowsLayout();
    const std::vector<LetterRow> r = LetterRows(lang, fmt);
    if (r.size() < 3) return {};
    const LetterRow &r1 = r[0], &r2 = r[1], &r3 = r[2];
    Row alt;
    if (!lang.layers.empty()) {
        Key a = Mod("", 1, "alt");
        a.altkey = true;
        alt.push_back(a);
    }
    const Row extra = Syms(lang.extra);
    std::optional<Row> num;
    if (lang.numrow) num = Syms(*lang.numrow);
    if (layout == "minimal") {
        // like a phone: comma and full stop beside Space, the Shift row's free spots get ? ' -
        std::set<std::string> used;
        for (const auto& row : r)
            for (const RowItem& c : row) used.insert(c.First());
        if (lang.numrow)
            for (const Pair& p : *lang.numrow) used.insert(p[0]);
        Row row2 = LKeys(r1);
        if (r1.size() < 11 && !used.count("'")) row2 = Concat(row2, Syms({{"'", "\""}}));
        if (row2.size() > r1.size()) used.insert("'");
        Row tail4 = Concat(alt, extra);
        const float room = std::max({11.f, float(row2.size()), float(r2.size()) + (r2.size() <= 9 ? 1.5f + 0.5f : 1.3f)});
        std::vector<Pair> order = {{"?", "!"}, {"'", "\""}, {"-", "_"}};
        const std::string l2 = lang.code.substr(0, 2);
        if (l2 == "fr" || l2 == "it" || l2 == "uk") order = {{"'", "\""}, {"?", "!"}, {"-", "_"}};
        for (const Key& k : Syms(order))
            if (1 + float(r3.size()) + float(tail4.size()) + 1 <= room + 1e-6f && !used.count((*k.sym)[0])) {
                tail4.push_back(k);
                used.insert((*k.sym)[0]);
            }
        Row bottom;
        float sp, tab;
        if (bottomrow == "laptop") {
            bottom = {Mod("Ctrl", 1.1f, "ctrl"), Mod("Fn", 1.0f, "fn"), Mod(".?123", 1.4f, "p123")};
            sp = 4.5f;
            tab = 1.0f;
        } else {
            bottom = {Mod(".?123", 1.6f, "p123")};
            sp = 6.2f;
            tab = 1.2f;
        }
        if (!used.count(",")) bottom = Concat(bottom, Syms({{",", ";"}}));
        bottom.push_back(Space(sp));
        if (!used.count(".")) bottom = Concat(bottom, Syms({{".", ":"}}));
        bottom.push_back(Mod("Tab", tab, "tab"));
        if (lang.mini) num = Concat(num ? *num : Digits(), Syms(*lang.mini));
        Row row3 = r2.size() <= 9 ? Row{Spacer(0.5f)} : Row{};
        row3 = Concat(Concat(row3, LKeys(r2)), Row{Enter(r2.size() <= 9 ? 1.5f : 1.3f)});
        return {Concat(num ? *num : Digits(), Row{Icon(1, "back", "backspace")}), row2, row3,
                Concat(Concat(Row{Mod("Shift", 1, "shift")}, LKeys(r3)), tail4), bottom};
    }
    if (IsIso(lang)) {
        std::vector<Row> out = TopRows(lang.numrow, lang.code != "en-GB", &lang);
        for (Row& row : IsoRows(lang, r, alt, extra)) out.push_back(row);
        out.push_back(BottomFull(bottomrow));
        return out;
    }
    Row row3 = Concat(Row{Mod("Tab", 1.5f, "tab")}, LKeys(r1));
    const bool own = lang.punct && lang.punct->empty();  // its own punctuation among the letters
    for (const Key& k : Concat(own ? Row{} : Syms({{"[", "{"}, {"]", "}"}}), Row{Sym({"\\", "|"}, 1.5f)}))
        if (Sum(row3) + k.w <= 15.01f) row3.push_back(k);
    row3[0].w += std::max(0.0f, 15 - Sum(row3));
    Row row4 = Concat(Row{Mod("Caps", 1.75f, "caps")}, LKeys(r2));
    for (const Key& k : Syms({{";", ":"}, {"'", "\""}})) {
        if (RowHasPair(r1, *k.sym) || RowHasPair(r3, *k.sym)) continue;  // already among the letters (Dvorak)
        if (Sum(row4) + k.w + 1.75f <= 15.01f) row4.push_back(k);
    }
    row4.push_back(Enter(std::max(1.75f, 15 - Sum(row4))));
    Row row5 = Concat(Concat(Concat(Row{Mod("Shift", 2.25f, "shift")}, LKeys(r3)), alt), extra);
    if (!own)
        for (const Key& k : Syms({{",", "<"}, {".", ">"}, {"/", "?"}}))
            if (!RowHasPair(r3, *k.sym)) row5.push_back(k);
    row5.push_back(Mod("Shift", std::max(1.25f, 15 - Sum(row5)), "shift"));
    if (row5.back().w > row5.front().w) std::swap(row5.back().w, row5.front().w);  // the left Shift gets the bigger key
    std::vector<Row> out = TopRows(lang.numrow, false, &lang);
    out.push_back(row3);
    out.push_back(row4);
    out.push_back(row5);
    out.push_back(BottomFull(bottomrow));
    return out;
}

std::vector<Row> Data::AdvancedRows(const Lang& lang, const std::string& fmt, const std::string& bottomrow) const {
    if (lang.flick) return FlickRows();
    if (lang.kana) return KanaRowsLayout();
    std::vector<Row> rows = LetterRowsLayout("full", lang, fmt, bottomrow);
    Row fkeys = {Mod("Esc", 1, "esc"), Spacer(1)};
    for (int g = 0; g < 3; g++) {
        for (int n = g * 4 + 1; n <= g * 4 + 4; n++) fkeys.push_back(Mod("F" + std::to_string(n), 1, "f" + std::to_string(n), true));
        if (g < 2) fkeys.push_back(Spacer(0.5f));
    }
    const Row bottom = {Mod("Ctrl", 1.5f, "ctrl"), Mod("Start", 1.25f, "start"), Mod("Alt", 1.25f, "alt-mod"), Space(6.5f),
                        Mod("Alt", 1.25f, "alt-mod"), Mod("Fn", 1.0f, "fn"), Mod("Ctrl", 1.5f, "ctrl")};
    std::vector<Row> main = {fkeys};
    for (size_t i = 1; i < 5 && i < rows.size(); i++) main.push_back(rows[i]);
    main.push_back(bottom);
    float U = 15;
    for (const Row& r : main) U = std::max(U, Sum(r));
    for (Row& r : main) Fit(r, U);
    auto gap = [] { return Spacer(0.5f); };
    auto nav = [](const std::string& label, const std::string& act) { return Mod(label, 1, act, true); };
    auto np = [](const std::string& d, const std::string& navk, const std::string& lab, float w = 1) {
        Key k = K(d, w);
        k.ins = d;
        k.np = navk.empty() ? "-" : navk;  // ("-": a numpad key that does nothing with Num Lock off)
        k.nplabel = lab;
        return k;
    };
    Key plus = K("+", 1);
    plus.ins = "+";
    plus.tall = true;
    auto insKey = [](const std::string& c) {
        Key k = K(c, 1);
        k.ins = c;
        return k;
    };
    Key enter = Enter(1, true, true);
    const std::vector<Row> side = {
        // 4.0, not 4.5: every row's main part is exactly 15.0 and every side block
        // below is 7.5 (3 nav + 0.5 gap + a 4-column numpad), so Spacer(4.0) makes the
        // top row 15.0 + 0.5 + 7.5 = 23.0 like all the others. With 4.5 this row was
        // 23.5 while the rest were 23.0: the warning below fired on every launch and
        // RowsFor's outer Fit() stretched a different flex key in every other row,
        // leaving the nav/numpad columns half a key out of line with the F-key row.
        {nav("PrtSc", "prtsc"), nav("ScrLk", "scrlk"), nav("Pause", "pause"), gap(), Spacer(4.0f)},
        {nav("Ins", "ins"), nav("Home", "home"), nav("PgUp", "pgup"), gap(), Mod("Num", 1, "numlock", true), insKey("/"),
         insKey("*"), insKey("-")},
        {nav("Del", "del"), nav("End", "end"), nav("PgDn", "pgdn"), gap(), np("7", "HOME", "Home"), np("8", "UP", "↑"),
         np("9", "PAGEUP", "PgUp"), plus},
        {Spacer(3), gap(), np("4", "LEFT", "←"), np("5", "", ""), np("6", "RIGHT", "→"), Spacer(1)},
        {Spacer(1), Icon(1, "up", "up"), Spacer(1), gap(), np("1", "END", "End"), np("2", "DOWN", "↓"),
         np("3", "PAGEDOWN", "PgDn"), enter},
        {Icon(1, "left", "left"), Icon(1, "down", "down"), Icon(1, "right", "right"), gap(), np("0", "INSERT", "Ins", 2),
         np(".", "DELETE", "Del"), Spacer(1)},
    };
    std::vector<Row> out;
    for (size_t i = 0; i < main.size() && i < side.size(); i++)
        out.push_back(Concat(Concat(main[i], Row{gap()}), side[i]));
    // Every row has to come to the same width: one that does not has no flex key either (that is
    // why it is short), so RowsFor's Fit() cannot stretch it and it renders centred instead of
    // left-aligned with the rest. That is exactly the "changed a width, forgot a constant" class
    // of bug this layout is exposed to, so say so instead of shipping it silently.
    if (!out.empty()) {
        float widest = 0;
        for (const Row& r : out) widest = std::max(widest, Sum(r));
        for (size_t i = 0; i < out.size(); i++)
            if (Sum(out[i]) < widest - 1e-3f)
                RC_LOGW("Keyboard: advanced row %zu is %.2f units wide, the widest is %.2f", i, Sum(out[i]), widest);
    }
    return out;
}

float Data::UnitsFor(const std::string& layout, const std::string& langCode, const std::string& fmt, const State& st) const {
    const Lang& lang = Language(langCode);
    const float base = layout == "minimal" || lang.kana ? 11.f : 15.f;
    const std::vector<Row> rows = layout == "advanced" ? AdvancedRows(lang, fmt, st.bottomrow)
                                                       : LetterRowsLayout(layout, lang, fmt, st.bottomrow);
    float m = base;
    for (const Row& r : rows) m = std::max(m, Sum(r));
    return m;
}

std::vector<Row> Data::EmojiRows(const std::string& layout, float U, const State& st) const {
    int cat = st.ecat;
    const int cols = layout == "minimal" ? 10 : 14;
    const float w = U / cols;
    const std::set<std::string> favset(st.efav.begin(), st.efav.end());
    const int ntabs = int(m_emojiCats.size()) + 1;
    // The data.json order is fixed: Recent, then the nine standard categories. The English names
    // in the resource stay as data; the tooltip label is the localized strings.cpp key below.
    static const char* kCatTipKeys[] = {
        "kb.tip.emojiRecent", "kb.tip.emojiFaces", "kb.tip.emojiPeople", "kb.tip.emojiNature",
        "kb.tip.emojiFood", "kb.tip.emojiTravel", "kb.tip.emojiActivities", "kb.tip.emojiObjects",
        "kb.tip.emojiSymbols", "kb.tip.emojiFlags"};
    Row tabs;
    for (size_t i = 0; i < m_emojiCats.size(); i++) {
        Key k = K(m_emojiCats[i].icon, U / ntabs);
        k.bar = true;
        k.act = "ecat:" + std::to_string(i);
        k.on = int(i) == cat;
        k.emoji = true;
        k.tip = (i < sizeof(kCatTipKeys) / sizeof(kCatTipKeys[0]))
                    ? Tr(kCatTipKeys[i])
                    : m_emojiCats[i].name;
        tabs.push_back(k);
    }
    Key fav = K("⭐", U / ntabs);
    fav.bar = true;
    fav.act = "ecat:" + std::to_string(kFavTab);
    fav.on = cat == kFavTab;
    fav.emoji = true;
    fav.tip = Tr("kb.tip.emojiFavorites");
    tabs.insert(tabs.begin() + std::min<size_t>(1, tabs.size()), fav);
    const int tone = st.etone;
    std::vector<std::string> all;
    if (cat == kFavTab) all = st.efav;
    else if (cat == 0) all = st.erecent;
    else if (cat > 0 && cat < int(m_emojiCats.size()))
        for (const std::string& e : m_emojiCats[cat].items) all.push_back(WithTone(e, tone));
    const int nrows = layout == "minimal" ? 3 : 4;  // the same height as the letters
    const int per = cols * nrows;
    const int pages = std::max(1, (int(all.size()) + per - 1) / per);
    const int pg = std::max(0, std::min(st.epage, pages - 1));
    m_emojiPages.store(pages, std::memory_order_relaxed);
    std::vector<Row> grid;
    for (int r = 0; r < nrows; r++) {
        Row row;
        for (int i = pg * per + r * cols; i < pg * per + (r + 1) * cols && i < int(all.size()); i++) {
            Key k = K(all[i], w);
            k.ins = all[i];
            k.emoji = true;
            k.fav = favset.count(all[i]) > 0;
            row.push_back(k);
        }
        auto message = [&](const char* text) {
            Key k = K(text, U);
            k.bar = true;
            k.uiFace = true;  // a translated sentence: Face::Keys has no fallback for its CJK glyphs
            k.act = "noop";
            k.fitlabel = true;
            return Row{k};
        };
        if (row.empty() && r == 0 && cat == 0) row = message(Tr("kb.tip.emojiRecentEmpty"));
        if (row.empty() && r == 0 && cat == kFavTab) row = message(Tr("kb.tip.emojiFavEmpty"));
        if (!row.empty() && !row[0].bar)
            while (int(row.size()) < cols) row.push_back(Spacer(w));
        grid.push_back(row.empty() ? Row{Spacer(U)} : row);
    }
    const float s = U / 11;
    Key left = Icon(1.0f * s, pg > 0 ? "epage:-1" : "noop", "left");
    left.off = pg == 0;
    Key right = Icon(1.0f * s, pg < pages - 1 ? "epage:1" : "noop", "right");
    right.off = pg >= pages - 1;
    Key hand = Mod(WithTone("✋", tone), 1.0f * s, "etone");
    hand.emoji = true;
    hand.tip = Tr("kb.tip.emojiSkinTone");
    Row bottom = {Mod("ABC", 1.5f * s, "abc"), left,
                  Mod(std::to_string(pg + 1) + " / " + std::to_string(pages), 1.0f * s, "noop", true), right, hand,
                  Space(4.0f * s), Icon(1.5f * s, "back", "backspace")};
    std::vector<Row> out = {Fit(tabs, U)};
    for (Row& r : grid) out.push_back(Fit(r, U));
    out.push_back(Fit(bottom, U));
    return out;
}

std::vector<Row> Data::RowsFor(const std::string& layoutIn, const std::string& page, const std::string& langCode,
                               const std::string& fmt, const State& st) const {
    std::string layout = layoutIn;
    const Lang& lang = Language(langCode);
    const float U = UnitsFor(layout, langCode, fmt, st);
    if (page == "emoji") return EmojiRows(lang.flick ? "minimal" : layout, U, st);
    auto pickKey = [](const std::string& label, float w, const std::string& act, bool on) {
        Key k = K(label, w);
        k.bar = true;
        k.act = act;
        k.on = on;
        k.pick = "";
        return k;
    };
    if (page == "fmt") {  // the key layout picker
        Row opts;
        for (const std::string& f : m_formatOrder) {
            std::string name, sample;
            std::vector<LetterRow> rows;
            if (f == "default") {
                name = "Default (" + lang.native + ")";
                rows = LetterRows(lang, "default");
            } else {
                auto it = m_formats.find(f);
                if (it == m_formats.end()) continue;
                name = it->second.first;
                rows = it->second.second;
            }
            if (!rows.empty()) {
                for (size_t i = 0; i < rows[0].size() && i < 6; i++) {
                    if (i) sample += " ";
                    sample += UpperWord(rows[0][i].First(), lang);
                }
            }
            Key k = K(name, U / 4);
            k.bar = true;
            k.act = "fmt:" + f;
            k.on = f == fmt;
            k.fitlabel = true;
            k.sample = sample;
            opts.push_back(k);
        }
        const size_t half = std::min<size_t>(4, opts.size());
        Row a(opts.begin(), opts.begin() + half), b(opts.begin() + half, opts.end());
        return {Fit(a, U), Fit(b, U)};
    }
    if (page == "lang") {  // each language once, in its own name, big enough to read
        const std::string cur = lang.code.substr(0, lang.code.find('-'));
        for (const Group& g : m_groups) {
            if (g.key != st.lgroup) continue;
            Row row;  // a language with more than one keyboard: which one
            for (const std::string& code : g.codes) {
                const Lang& l = Language(code);
                row.push_back(pickKey(l.pick[1].empty() ? l.native : l.pick[1], U / std::max<size_t>(3, g.codes.size()),
                                      "lang:" + code, code == lang.code));
            }
            Row back = {pickKey("‹  " + g.name, U / 3, "lback", false)};
            return {Fit(row, U), Fit(back, U)};
        }
        const int per = kLangCols * kLangRows;
        const int pages = std::max(1, (int(m_groups.size()) + per - 1) / per);
        const int pg = std::max(0, std::min(pages - 1, st.lpage));
        std::vector<Row> rows;
        for (int i = pg * per; i < std::min<int>(int(m_groups.size()), (pg + 1) * per); i += kLangCols) {
            Row row;
            for (int j = i; j < std::min<int>(int(m_groups.size()), i + kLangCols); j++) {
                const Group& g = m_groups[j];
                row.push_back(pickKey(g.name + (g.codes.size() > 1 ? "  ›" : ""), U / kLangCols,
                                      g.codes.size() > 1 ? "lgroup:" + g.key : "lang:" + g.codes[0], g.key == cur));
            }
            rows.push_back(row);
        }
        while (int(rows.size()) < kLangRows) rows.push_back({Spacer(U / kLangCols)});
        if (pages > 1) {
            Key l = pickKey("", U / 8, pg > 0 ? "lpage:-1" : "noop", false),
                r = pickKey("", U / 8, pg < pages - 1 ? "lpage:+1" : "noop", false);
            l.icon = "left";
            r.icon = "right";
            l.off = pg == 0;
            r.off = pg >= pages - 1;
            l.pick.reset();
            r.pick.reset();
            Key n = pickKey(std::to_string(pg + 1) + " / " + std::to_string(pages), U / 6, "noop", false);
            n.pick.reset();
            rows.push_back({l, n, r});
        }
        for (Row& r : rows) Fit(r, U);
        return rows;
    }
    if (page == "abc") {
        std::vector<Row> rows = layout == "advanced" ? AdvancedRows(lang, fmt, st.bottomrow)
                                                     : LetterRowsLayout(layout, lang, fmt, st.bottomrow);
        for (Row& r : rows) Fit(r, U);
        return rows;
    }
    if (lang.kana || lang.flick) layout = "minimal";  // Flick's digits and symbols use the compact 11-unit rows
    const bool mini = layout == "minimal";
    const float f = mini ? 11.f / 15 : 1.0f, cw = mini ? 1.1f : 1.5f;
    const float s = 15.f / 11 * f;
    const Row bottom = {Mod("ABC", 1.6f * s, "abc"), Mod("Tab", 1.2f * s, "tab"), Space(5.6f * s), Enter(2.6f * s)};
    std::vector<Row> rows;
    if (!mini) {
        const std::vector<Row> fullRows = LetterRowsLayout("full", lang, fmt, st.bottomrow);
        if (!fullRows.empty()) rows.push_back(fullRows[0]);
    }
    const std::string& cur = lang.currency;
    if (page == "123") {
        rows.push_back(Digits(cw));
        rows.push_back(Ins({"#", "@", cur, "&", "*", "(", ")", "-", "_", "/"}, cw));
        rows.push_back(Ins({"!", "?", ".", ",", "'", "\"", ":", ";", "=", "+"}, cw));
        rows.push_back(Concat(Concat(Row{Mod("#+=", 1.65f * s, "psym")}, Ins({"%", "^", "~", "`", "|", "\\", "<"}, cw)),
                              Row{Icon(1.65f * s, "back", "backspace")}));
    } else {
        const std::string money = cur != "$" ? "$" : "€";
        rows.push_back(Ins({"[", "]", "{", "}", "<", ">", "^", "~", "`", "|"}, cw));
        rows.push_back(Ins({"\\", "/", "=", "+", "-", "_", "*", "&", "%", money}, cw));
        rows.push_back(Ins({"@", "#", "!", "?", ";", ":", "'", "\"", ",", "."}, cw));
        rows.push_back(Concat(Concat(Row{Mod("123", 1.65f * s, "p123")},
                                     Ins({"(", ")", ":)", ";)", "...", "->", ".com"}, cw)),
                              Row{Icon(1.65f * s, "back", "backspace")}));
    }
    rows.push_back(bottom);
    for (Row& r : rows) Fit(r, U);
    return rows;
}

namespace {

// The strings.cpp key a bar tooltip is localized under, or null for an action that has none.
// Declared here and defined below Data::BarItems on purpose, and the same reason keeps the
// definition out of that function: tools/test-headset-layer-contracts.py asserts which actions the
// bar carries by looking for their literals inside it.
const char* BarTipKey(const std::string& act);

}  // namespace

Row Data::BarItems(const State& st) const {
    auto b = [](const std::string& act, const std::string& icon, const std::string& tip, bool wide = false) {
        Key k = K("", 0.95f);
        k.bar = true;
        k.act = act;
        k.icon = icon;
        k.tip = tip;
        k.wide = wide;
        return k;
    };
    Key minimal = b("lay-minimal", "lay-minimal", "Minimal", true), full = b("lay-full", "lay-full", "Standard", true),
        advanced = b("lay-advanced", "lay-advanced", "Full", true);
    minimal.on = st.layout == "minimal";
    full.on = st.layout == "full";
    advanced.on = st.layout == "advanced";
    Key emoji = b("emoji", "emoji", "Emoticon", true);
    emoji.on = st.page == "emoji";
    Key swipe = b("swipe", "swipe", "Swipe typing");
    swipe.on = st.swipe;
    Key curve = b("curve", "curve", "Curved keyboard");
    curve.off = !st.curved;
    Key panel = b("panel", "panel", "Backdrop");
    panel.off = !st.panel;
    // One compact strip: the three layouts, the editing shortcuts, the four toggles and close.
    // The old "..." drawer, the PC input-method badge, Ctrl+Alt+Del and the keyboard-recenter
    // key are gone: the drawer hid everyday keys behind another press, the badge had no icon and
    // only repeated its tooltip, Ctrl+Alt+Del switches Windows to a secure desktop this stream
    // cannot show, and the keyboard is already in front of the eyes when its bar is visible.
    // Everything that remains sits together instead of being spread out by wide spacers.
    Row bar{minimal, full, advanced, Spacer(0.35f), b("undo", "undo", "Undo"), b("cut", "cut", "Cut"),
            b("copy", "copy", "Copy"), b("paste", "paste", "Paste"), b("selall", "selall", "Select all"),
            Spacer(0.35f), emoji, swipe, curve, panel, Spacer(0.35f), b("hide", "close", "Close keyboard")};
    for (Key& k : bar)
        if (const char* key = BarTipKey(k.act)) k.tip = Tr(key);
    return bar;
}

namespace {

const char* BarTipKey(const std::string& act) {
    // Below Data::BarItems so its literals cannot stand in for the bar's own; see the declaration.
    static const std::map<std::string, const char*> kTipKeys{
        {"undo", "kb.tip.undo"},           {"cut", "kb.tip.cut"},
        {"copy", "kb.tip.copy"},           {"paste", "kb.tip.paste"},
        {"selall", "kb.tip.selectAll"},    {"lay-minimal", "kb.tip.minimal"},
        {"lay-full", "kb.tip.standard"},   {"lay-advanced", "kb.tip.full"},
        {"hide", "kb.tip.hide"},           {"emoji", "kb.tip.emoji"},
        {"swipe", "kb.tip.swipe"},         {"curve", "kb.tip.curved"},
        {"panel", "kb.tip.backdrop"},
    };
    const auto it = kTipKeys.find(act);
    return it == kTipKeys.end() ? nullptr : it->second;
}

}  // namespace

}  // namespace rv::kb

