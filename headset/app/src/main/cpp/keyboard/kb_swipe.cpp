#include "kb_swipe.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <string_view>

#include "kb_layout.h"
#include "platform/assets.h"

namespace rv::kb {

namespace {

constexpr int N = 32;  // points each path is resampled to
const std::map<std::string, std::string> kLigatures = {{"œ", "oe"}, {"æ", "ae"}, {"ß", "ss"}, {"ĳ", "ij"}};

bool IsFinitePt(const Pt& p) { return std::isfinite(p.x) && std::isfinite(p.y); }

float Dist(const Pt& a, const Pt& b) { return std::hypot(a.x - b.x, a.y - b.y); }

float PathLength(const std::vector<Pt>& p) {
    float s = 0;
    for (size_t i = 1; i < p.size(); i++) s += Dist(p[i - 1], p[i]);
    return s;
}

std::vector<Pt> Resample(const std::vector<Pt>& pts, int n = N) {
    if (pts.empty() || n <= 0) return {};
    if (pts.size() == 1 || n == 1) return std::vector<Pt>(size_t(n), pts[0]);
    std::vector<float> d;
    d.reserve(pts.size());
    d.push_back(0.f);
    for (size_t i = 1; i < pts.size(); i++) d.push_back(d.back() + Dist(pts[i - 1], pts[i]));
    const float total = d.back();
    if (!std::isfinite(total) || total <= 1e-6f) return std::vector<Pt>(size_t(n), pts[0]);
    std::vector<Pt> out;
    out.reserve(size_t(n));
    size_t j = 0;
    for (int i = 0; i < n; i++) {
        const float t = total * float(i) / float(n - 1);
        while (j + 2 < d.size() && d[j + 1] < t) j++;
        const float seg = d[j + 1] - d[j];
        const float a = seg > 1e-6f ? std::clamp((t - d[j]) / seg, 0.f, 1.f) : 0.f;
        out.push_back({pts[j].x + (pts[j + 1].x - pts[j].x) * a, pts[j].y + (pts[j + 1].y - pts[j].y) * a});
    }
    return out;
}

// Average distance between two paths after letting them stretch against each other (time warping).
float Dtw(const std::vector<Pt>& a, const std::vector<Pt>& b, int band = 5) {
    const int na = int(a.size());
    const int nb = int(b.size());
    const float inf = std::numeric_limits<float>::infinity();
    if (na <= 0 || nb <= 0) return inf;
    const int effBand = std::max(band, std::abs(na - nb));
    if (nb <= N) {
        std::array<float, N + 1> prev{}, cur{};
        prev.fill(inf);
        prev[0] = 0.f;
        for (int i = 1; i <= na; i++) {
            cur.fill(inf);
            const int j0 = std::max(1, i - effBand);
            const int j1 = std::min(nb, i + effBand);
            for (int j = j0; j <= j1; j++) {
                const float c = Dist(a[size_t(i - 1)], b[size_t(j - 1)]);
                cur[size_t(j)] = c + std::min({prev[size_t(j)], prev[size_t(j - 1)], cur[size_t(j - 1)]});
            }
            prev.swap(cur);
        }
        return prev[size_t(nb)] / float(na);
    }
    std::vector<float> prev(size_t(nb) + 1, inf), cur(size_t(nb) + 1, inf);
    prev[0] = 0.f;
    for (int i = 1; i <= na; i++) {
        std::fill(cur.begin(), cur.end(), inf);
        const int j0 = std::max(1, i - effBand);
        const int j1 = std::min(nb, i + effBand);
        for (int j = j0; j <= j1; j++) {
            const float c = Dist(a[size_t(i - 1)], b[size_t(j - 1)]);
            cur[size_t(j)] = c + std::min({prev[size_t(j)], prev[size_t(j - 1)], cur[size_t(j - 1)]});
        }
        prev.swap(cur);
    }
    return prev[size_t(nb)] / float(na);
}

// How closely the swipe passes over each letter of a word, in order: (average, worst) distance.
std::pair<float, float> Passes(const std::vector<Pt>& path, const std::vector<Pt>& letters) {
    const size_t n = path.size();
    const float inf = std::numeric_limits<float>::infinity();
    if (n == 0 || letters.empty()) return {inf, inf};
    std::vector<float> prev(n, inf), cur(n, inf), d(n);
    std::vector<std::pair<float, float>> best(n), nb(n);
    std::vector<uint8_t> has(n, 0), nhas(n, 0);
    for (size_t li = 0; li < letters.size(); li++) {
        for (size_t j = 0; j < n; j++) d[j] = Dist(path[j], letters[li]);
        if (li == 0) {
            cur = d;
            for (size_t j = 0; j < n; j++) best[j] = {d[j], d[j]};
            std::fill(has.begin(), has.end(), uint8_t(1));
        } else {
            std::fill(cur.begin(), cur.end(), inf);
            std::fill(nhas.begin(), nhas.end(), uint8_t(0));
            float run = inf;
            std::pair<float, float> runB{};
            bool runHas = false;
            for (size_t j = 0; j < n; j++) {
                if (prev[j] < run) {
                    run = prev[j];
                    runB = best[j];
                    runHas = has[j] != 0;
                }
                if (runHas) {
                    cur[j] = run + d[j];
                    nb[j] = {cur[j], std::max(runB.second, d[j])};
                    nhas[j] = 1;
                }
            }
            best.swap(nb);
            has.swap(nhas);
        }
        prev.swap(cur);
    }
    size_t j = 0;
    for (size_t i = 1; i < n; i++)
        if (prev[i] < prev[j]) j = i;
    return {prev[j] / float(letters.size()), best[j].second};
}

}  // namespace

bool Decoder::Available(const std::string& lang2) {
    std::lock_guard<std::recursive_mutex> l(m_lock);
    auto it = m_available.find(lang2);
    if (it != m_available.end()) return it->second;
    std::vector<uint8_t> probe;
    const bool ok = !lang2.empty() && m_assets.Read(("keyboard/words/" + lang2 + ".txt").c_str(), probe);
    if (ok) {
        std::vector<std::string> words;
        const std::string_view text(reinterpret_cast<const char*>(probe.data()), probe.size());
        size_t start = 0;
        if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF &&
            static_cast<unsigned char>(text[1]) == 0xBB && static_cast<unsigned char>(text[2]) == 0xBF) {
            start = 3;
        }
        while (start < text.size()) {
            size_t end = text.find('\n', start);
            if (end == std::string_view::npos) end = text.size();
            size_t trimEnd = end;
            while (trimEnd > start && (text[trimEnd - 1] == '\r' || text[trimEnd - 1] == ' ')) trimEnd--;
            if (trimEnd > start) words.emplace_back(text.substr(start, trimEnd - start));
            if (end == text.size()) break;
            start = end + 1;
        }
        m_lists[lang2] = std::move(words);
    }
    m_available[lang2] = ok;
    return ok;
}

const std::vector<std::string>& Decoder::Words(const std::string& lang2) {
    std::lock_guard<std::recursive_mutex> l(m_lock);
    static const std::vector<std::string> none;
    if (!Available(lang2)) return none;
    return m_lists[lang2];
}

Decoder::Index& Decoder::IndexFor(const std::string& lang2, const std::map<std::string, Pt>& keys) {
    std::lock_guard<std::recursive_mutex> l(m_lock);
    std::string sig = lang2;
    for (const auto& [k, p] : keys) {
        const int ix = std::isfinite(p.x) ? int(p.x) : 0;
        const int iy = std::isfinite(p.y) ? int(p.y) : 0;
        sig += "|" + k + ":" + std::to_string(ix) + "," + std::to_string(iy);
    }
    if (sig == m_indexSig) return m_index;
    m_index.clear();
    m_indexSig = sig;
    const Data& data = Data::Get();
    const auto& words = Words(lang2);
    for (int rank = 0; rank < int(words.size()); rank++) {
        std::vector<std::string> seq;
        bool ok = true;
        for (const std::string& c : Chars(words[rank])) {
            std::string k = keys.count(c) ? c : data.Base(c);
            std::vector<std::string> parts;
            if (keys.count(k)) {
                parts = {k};
            } else if (auto lig = kLigatures.find(c); lig != kLigatures.end()) {
                bool all = true;
                for (char x : lig->second) all = all && keys.count(std::string(1, x));
                if (all)
                    for (char x : lig->second) parts.push_back(std::string(1, x));
            }
            if (parts.empty()) {
                ok = false;
                break;
            }
            for (const std::string& p : parts)
                if (seq.empty() || seq.back() != p) seq.push_back(p);
        }
        if (!ok || seq.size() < 2) continue;
        Entry e;
        e.rank = rank;
        e.word = words[rank];
        e.seq = std::move(seq);
        const std::string first = e.seq.front();
        const std::string last = e.seq.back();
        m_index[{first, last}].push_back(std::move(e));
    }
    return m_index;
}

void Decoder::Warm(const std::string& lang2, const std::map<std::string, Pt>& keys) {
    if (lang2.empty()) return;
    std::lock_guard<std::recursive_mutex> l(m_lock);
    if (!Available(lang2)) return;
    if (!keys.empty()) IndexFor(lang2, keys);
}

std::vector<std::string> Decoder::Decode(const std::string& lang2, const std::vector<Pt>& path,
                                         const std::map<std::string, Pt>& keys, float keyw, size_t n) {
    if (n == 0 || path.size() < 2 || keys.empty() || !(keyw > 0.f) || !std::isfinite(keyw)) return {};
    bool allFinite = true;
    for (const Pt& p : path) {
        if (!IsFinitePt(p)) {
            allFinite = false;
            break;
        }
    }
    std::vector<Pt> filtered;
    const std::vector<Pt>* usePath = &path;
    if (!allFinite) {
        filtered.reserve(path.size());
        for (const Pt& p : path)
            if (IsFinitePt(p)) filtered.push_back(p);
        if (filtered.size() < 2) return {};
        usePath = &filtered;
    }
    const float wFreq = 0.03f, wLen = 0.08f, wEnds = 0.12f, wPass = 0.3f, wWorst = 0.3f, passMax = 1.6f;
    std::lock_guard<std::recursive_mutex> l(m_lock);
    Index& idx = IndexFor(lang2, keys);
    const Pt s = usePath->front(), e = usePath->back();
    auto near = [&](const Pt& p, float r) {
        std::vector<std::string> out;
        for (const auto& [k, c] : keys)
            if (IsFinitePt(c) && Dist(c, p) <= r * keyw) out.push_back(k);
        return out;
    };
    const auto starts = near(s, 1.25f), ends = near(e, 1.25f);
    if (starts.empty() || ends.empty()) return {};
    const std::vector<Pt> user = Resample(*usePath);
    if (user.size() < size_t(N)) return {};
    const float ulen = PathLength(*usePath) / keyw;
    if (!std::isfinite(ulen)) return {};
    struct Scored {
        float score;
        int rank;
        Entry* entry;
    };
    auto byScore = [](const Scored& x, const Scored& y) { return x.score != y.score ? x.score < y.score : x.rank < y.rank; };
    std::vector<Scored> scored;
    for (const std::string& a : starts)
        for (const std::string& b : ends) {
            auto it = idx.find({a, b});
            if (it == idx.end()) continue;
            for (Entry& en : it->second) {
                if (!en.shaped) {  // a word's ideal path never changes for this keyboard: worked out once
                    en.ideal.clear();
                    en.ideal.reserve(en.seq.size());
                    bool validIdeal = true;
                    for (const std::string& k : en.seq) {
                        auto kit = keys.find(k);
                        if (kit == keys.end() || !IsFinitePt(kit->second)) {
                            validIdeal = false;
                            break;
                        }
                        en.ideal.push_back(kit->second);
                    }
                    if (!validIdeal || en.ideal.size() < 2) {
                        en.ideal.clear();
                        en.length = 0.f;
                        en.shaped = true;
                        continue;
                    }
                    en.length = PathLength(en.ideal);
                    en.shaped = true;
                }
                if (en.ideal.size() < 2) continue;
                const float ilen = en.length / keyw;
                if (!std::isfinite(ilen) || ilen > ulen * 2.2f + 1.5f || ulen > ilen * 2.2f + 1.5f) continue;
                if (!en.resampled) {
                    en.resampledPts = Resample(en.ideal);
                    en.resampled = true;
                }
                if (en.resampledPts.size() < size_t(N)) continue;
                float dist = 0;
                for (int i = 0; i < N; i++) dist += Dist(user[size_t(i)], en.resampledPts[size_t(i)]);
                dist /= float(N) * keyw;
                const float endsOff = (Dist(s, en.ideal.front()) + Dist(e, en.ideal.back())) / keyw;
                const float score = dist + wFreq * std::log(float(en.rank) + 20) + wLen * std::fabs(ilen - ulen) / (ilen + 1) +
                                    wEnds * endsOff;
                if (!std::isfinite(score)) continue;
                scored.push_back({score, en.rank, &en});
            }
        }
    const size_t topK = std::min<size_t>(scored.size(), 60);
    if (scored.size() > topK) {
        std::partial_sort(scored.begin(), scored.begin() + ptrdiff_t(topK), scored.end(), byScore);
    } else {
        std::sort(scored.begin(), scored.end(), byScore);
    }
    // second pass on the best few: time warping, and the swipe really went over every letter, in order
    std::vector<Scored> best, far;
    best.reserve(topK);
    const std::vector<Pt> fine = Resample(*usePath, 64);
    for (size_t i = 0; i < topK; i++) {
        Entry& en = *scored[i].entry;
        const float ilen = en.length / keyw;
        const float endsOff = (Dist(s, en.ideal.front()) + Dist(e, en.ideal.back())) / keyw;
        const float dtw = Dtw(user, en.resampledPts) / keyw;
        auto [avg, worst] = Passes(fine, en.ideal);
        avg /= keyw;
        worst /= keyw;
        const float sc = dtw + wPass * avg + wFreq * std::log(float(en.rank) + 20) + wLen * std::fabs(ilen - ulen) / (ilen + 1) +
                         wEnds * endsOff;
        if (!std::isfinite(sc) || !std::isfinite(worst)) continue;
        const float finalScore = sc + wWorst * std::max(0.0f, worst - 0.7f);
        if (!std::isfinite(finalScore)) continue;
        (worst <= passMax ? best : far).push_back({finalScore, en.rank, &en});
    }
    std::sort(best.begin(), best.end(), byScore);
    std::sort(far.begin(), far.end(), byScore);
    best.insert(best.end(), far.begin(), far.end());
    std::vector<std::string> out;
    out.reserve(std::min(n, best.size()));
    for (const Scored& x : best) {
        if (std::find(out.begin(), out.end(), x.entry->word) == out.end()) out.push_back(x.entry->word);
        if (out.size() >= n) break;
    }
    return out;
}

std::vector<std::string> Decoder::Completions(const std::string& lang2, const std::string& p, size_t n) {
    if (n == 0 || p.empty()) return {};
    std::lock_guard<std::recursive_mutex> l(m_lock);
    if (m_compLang != lang2) {
        m_compIndex.clear();
        const auto& words = Words(lang2);
        const Data& data = Data::Get();
        m_compIndex.reserve(words.size());
        for (int r = 0; r < int(words.size()); r++) m_compIndex.push_back({data.LowerWord(words[r]), r});
        std::sort(m_compIndex.begin(), m_compIndex.end());
        m_compLang = lang2;
    }
    auto lo = std::lower_bound(m_compIndex.begin(), m_compIndex.end(), std::make_pair(p, -1));
    auto hi = std::lower_bound(m_compIndex.begin(), m_compIndex.end(), std::make_pair(p + "\xF4\x8F\xBF\xBF", -1));
    std::vector<int> ranks;
    ranks.reserve(size_t(std::distance(lo, hi)));
    for (auto it = lo; it != hi; ++it)
        if (it->first.size() > p.size()) ranks.push_back(it->second);
    // The exact prefix is already filtered out above (strictly longer only), so the caller's n is
    // the number of completions to return: n + 1 returned one extra (and wrapped to 0 at SIZE_MAX).
    const size_t limit = std::min(ranks.size(), n);
    if (ranks.size() > limit) {
        std::partial_sort(ranks.begin(), ranks.begin() + ptrdiff_t(limit), ranks.end());
    } else {
        std::sort(ranks.begin(), ranks.end());
    }
    const auto& words = Words(lang2);
    std::vector<std::string> out;
    out.reserve(limit);
    for (size_t i = 0; i < limit; i++) {
        if (ranks[i] >= 0 && size_t(ranks[i]) < words.size()) out.push_back(words[size_t(ranks[i])]);
    }
    return out;
}

}  // namespace rv::kb

