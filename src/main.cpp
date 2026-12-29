#include <Geode/Geode.hpp>
#include <set>
#include <map>
#include <cstdlib>
#include <Geode/utils/web.hpp>
#include <Geode/utils/async.hpp>
#include <random>
#include <sstream>
#include <cstdio>
#include <chrono>
#include <Geode/modify/EditorPauseLayer.hpp>
#include <Geode/ui/TextInput.hpp>

using namespace geode::prelude;

namespace {
double kSpeed = 311.58;           // set by difficulty   // level units per second at 1x speed
constexpr double kTau = 6.283185307179586;
constexpr int kPlayLayer = 90;      // editor layers this mod owns
constexpr int kDecoLayer = 91;

struct Tick { double time; float power; };
struct Beats { double bpm = 120; std::vector<Tick> grid; }; // grid is in half beats

// Decodes the song and measures how sharply it gets louder every ~10 ms.
bool readOnsets(std::string const& path, std::vector<float>& flux, double& dt) {
    auto system = FMODAudioEngine::sharedEngine()->m_system;
    FMOD::Sound* sound = nullptr;
    if (system->createSound(path.c_str(), FMOD_CREATESAMPLE, nullptr, &sound) != FMOD_OK) return false;
    FMOD_SOUND_FORMAT format;
    int channels = 0;
    float rate = 0;
    unsigned int bytes = 0, len1 = 0, len2 = 0;
    void *data1 = nullptr, *data2 = nullptr;
    sound->getFormat(nullptr, &format, &channels, nullptr);
    sound->getDefaults(&rate, nullptr);
    sound->getLength(&bytes, FMOD_TIMEUNIT_PCMBYTES);
    bool pcm16 = format == FMOD_SOUND_FORMAT_PCM16;
    if ((!pcm16 && format != FMOD_SOUND_FORMAT_PCMFLOAT) || channels < 1 || rate < 8000 ||
        sound->lock(0, bytes, &data1, &data2, &len1, &len2) != FMOD_OK) {
        sound->release();
        return false;
    }
    size_t frames = len1 / ((pcm16 ? 2 : 4) * channels);
    size_t hop = static_cast<size_t>(rate / 100);
    dt = hop / static_cast<double>(rate);
    float low = 0, smooth = 1.f - std::exp(-static_cast<float>(kTau) * 150.f / rate);
    float lastAll = 0, lastLow = 0;
    for (size_t start = 0; start + hop <= frames; start += hop) {
        float all = 0, bass = 0;
        for (size_t i = start; i < start + hop; i++) {
            float s = 0;
            for (int c = 0; c < channels; c++) {
                s += pcm16 ? static_cast<int16_t*>(data1)[i * channels + c] / 32768.f
                           : static_cast<float*>(data1)[i * channels + c];
            }
            s /= channels;
            low += smooth * (s - low);
            all += s * s;
            bass += low * low;
        }
        all = std::sqrt(all / hop);
        bass = std::sqrt(bass / hop);
        flux.push_back(std::max(0.f, all - lastAll) + 2.f * std::max(0.f, bass - lastLow));
        lastAll = all;
        lastLow = bass;
    }
    sound->unlock(data1, data2, len1, len2);
    sound->release();
    return flux.size() > 500;
}

// Finds the tempo and where the first beat falls, then samples the song on that grid.
Beats findBeats(std::vector<float> const& flux, double dt) {
    Beats out;
    double best = -1, angle = 0;
    for (int k = 0; k <= 4500; k++) {
        double bpm = 90 + k * 0.02;
        double w = kTau * bpm / 60 * dt;
        double cs = std::cos(w), sn = -std::sin(w);
        double cr = std::cos(w / 2), ci = -std::sin(w / 2);
        double re = 0, im = 0;
        for (float v : flux) {
            re += v * cr;
            im += v * ci;
            double next = cr * cs - ci * sn;
            ci = cr * sn + ci * cs;
            cr = next;
        }
        if (re * re + im * im > best) {
            best = re * re + im * im;
            out.bpm = bpm;
            angle = std::atan2(im, re);
        }
    }
    double period = 60 / out.bpm;
    double first = std::fmod(period - angle / kTau * period, period);
    // fine tune where the beat falls, to a few milliseconds
    double bestSum = -1, rough = first;
    for (int k = -10; k <= 10; k++) {
        double start = rough + k * 0.003, sum = 0;
        for (double t = start; t < flux.size() * dt; t += period) {
            double pos = t / dt - 0.5;
            int i = static_cast<int>(std::floor(pos));
            if (i >= 0 && i + 1 < static_cast<int>(flux.size()))
                sum += flux[i] * (1 - (pos - i)) + flux[i + 1] * (pos - i);
        }
        if (sum > bestSum) { bestSum = sum; first = start; }
    }
    if (first < 0) first += period;
    for (double t = first; t < flux.size() * dt; t += period / 2) {
        int mid = static_cast<int>(t / dt);
        float power = 0;
        for (int i = std::max(0, mid - 4); i <= mid + 4 && i < static_cast<int>(flux.size()); i++)
            power = std::max(power, flux[i]);
        out.grid.push_back({t, power});
    }
    return out;
}

float average(std::vector<Tick> const& grid, int from, int to) {
    float sum = 0;
    int n = 0;
    for (int i = std::max(0, from); i < to && i < static_cast<int>(grid.size()); i++, n++) sum += grid[i].power;
    return n ? sum / n : 0.f;
}

// ---- level generator ----
struct Shape { std::string kind, color; float x, y, w, h, a; int r; };
struct Plan { std::string bg, ground, accent, body, shard; std::vector<int> modes; std::vector<Shape> center, boss, scenery; };
double kJumpV = 603.7;
constexpr double kGravity = 2794;
double rise(double d) { double t = d / kSpeed; return kJumpV * t - kGravity * t * t / 2; }
double landDistance(double dh) { return kSpeed * (kJumpV + std::sqrt(kJumpV * kJumpV - 2 * kGravity * dh)) / kGravity; }

struct Theme { char const* name; char const* words; int bg[3], ground[3], accent[3], body[3]; int prop, prop2, skyline; };
constexpr Theme kThemes[] = {
    {"Neon", "neon cyber tech city", {14, 8, 45}, {25, 12, 70}, {0, 255, 255}, {18, 14, 50}, 236, 1764, 0},
    {"Jolly", "happy jolly fun candy christmas cute", {80, 175, 255}, {70, 190, 110}, {255, 255, 255}, {235, 80, 150}, 1587, 1519, 3},
    {"Demon", "demon hell evil dark scary horror blood", {60, 0, 0}, {25, 0, 0}, {255, 30, 20}, {10, 0, 0}, 1707, 1596, 1},
    {"Ice", "ice snow winter cold frozen", {30, 90, 165}, {90, 160, 225}, {230, 250, 255}, {30, 65, 120}, 3086, 1519, 1},
    {"Galaxy", "space galaxy star night dream", {16, 4, 45}, {40, 10, 85}, {200, 140, 255}, {25, 8, 55}, 1519, 236, 2},
    {"Lava", "lava fire volcano orange", {75, 22, 0}, {45, 10, 0}, {255, 160, 20}, {35, 10, 5}, 1707, 236, 1},
    {"Ocean", "ocean water sea underwater beach", {0, 60, 110}, {0, 40, 80}, {60, 255, 220}, {0, 30, 60}, 236, 1764, 2},
    {"Forest", "forest jungle nature green", {15, 70, 45}, {10, 45, 25}, {170, 255, 90}, {12, 40, 22}, 48, 1764, 1},
    {"Sunset", "sunset retro vapor pink summer", {120, 35, 100}, {60, 15, 70}, {255, 200, 80}, {50, 12, 60}, 236, 48, 0},
};

struct Out {
    std::string play, deco, name;
    std::vector<double> taps;
    std::set<std::pair<int, int>> cells;
    void obj(int id, double x, double y, int rot = 0) {
        play += fmt::format("1,{},2,{:.1f},3,{:.1f},6,{},20,90", id, x, y, rot);
        play += id == 8 ? ",21,900,22,900;" : ";"; // spikes are black silhouettes
    }
    void block(int col, int row) {
        if (row >= 0 && cells.insert({col, row}).second)
            play += fmt::format("1,1,2,{},3,{},21,905,22,905,96,1,20,90;", col * 30 + 15, row * 30 + 15);
    }
    void art(int id, double x, double y, int ch, int z, double scale = 1, int rot = 0) {
        deco += fmt::format("1,{},2,{:.1f},3,{:.1f},21,{},22,{},24,{},32,{:.2f},6,{},96,1,121,1,20,91;",
            id, x, y, ch, ch, z, scale, rot);
    }
    void trig(int id, double x, std::string const& keys) {
        deco += fmt::format("1,{},2,{:.1f},3,{},{},20,91;", id, x, 400 + id % 300, keys);
    }
    void color(double x, int ch, int const* c, double k, int blend = 0, double alpha = 1) {
        trig(899, x, fmt::format("7,{},8,{},9,{},10,0.4,23,{},17,{},35,{:.2f}", std::min(255, int(c[0] * k)),
            std::min(255, int(c[1] * k)), std::min(255, int(c[2] * k)), ch, blend, alpha));
    }
    void pulse(double x, int ch, int const* c, double fade) {
        trig(1006, x, fmt::format("7,{},8,{},9,{},45,0,46,0.03,47,{:.2f},51,{},52,0",
            std::min(255, c[0] + 80), std::min(255, c[1] + 80), std::min(255, c[2] + 80), fade, ch));
    }
};

// seed shapes the level, lookSeed and lookText shape the decoration
Out generate(Beats const& song, int diff, std::string layoutText, std::string lookText, double offset,
             unsigned seed, unsigned lookSeed, Plan const& plan, std::vector<int> const& layoutModes, bool boss) {
    auto lower = [](std::string& s) { for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c))); };
    lower(layoutText);
    lower(lookText);
    constexpr double speed[] = {311.58, 311.58, 387.42, 387.42, 468.0};
    constexpr double jump[] = {603.7, 603.7, 616.7, 616.7, 606.4};
    constexpr int speedPortal[] = {201, 201, 202, 202, 203};
    constexpr double minGap[] = {1.4, 0.9, 0.55, 0.42, 0.22};
    constexpr float needed[] = {1.0f, 0.8f, 0.6f, 0.4f, 0.15f};
    constexpr int shipGap[] = {105, 95, 85, 75, 66}, waveGap[] = {72, 62, 52, 42, 33};
    constexpr int portals[] = {12, 47, 13, 660, 1331}; // cube, ball, ship, wave, spider
    constexpr char const* modeWords[] = {"cube", "ball", "ship", "wave", "spider"};
    kSpeed = speed[diff];
    kJumpV = jump[diff];
    std::mt19937 rng(seed);
    auto pick = [&](int n) { return static_cast<int>(rng() % n); };
    std::vector<int> wanted;
    for (int m = 0; m < 5; m++) if (layoutText.find(modeWords[m]) != std::string::npos) wanted.push_back(m);

    auto const& grid = song.grid;
    int size = static_cast<int>(grid.size());
    float global = average(grid, 0, size);
    double period = 60 / song.bpm;
    auto xAt = [&](int i) { return (grid[i].time - offset) * kSpeed; };
    Out out;
    out.obj(speedPortal[diff], 0, 45);
    int first = 0;
    while (first < size && grid[first].time < offset + 0.5) first++;
    std::vector<std::pair<double, int>> sections;

    int previous = -1, total = (size - first + 15) / 16;
    double bossStart = -1, bossEnd = -1;
    struct Beam { double from, to, y; };
    std::vector<Beam> beams;
    for (int from = first; from < size; from += 16) {
        int to = std::min(size, from + 16);
        double start = xAt(from), end = xAt(to - 1) + period * kSpeed / 2;
        double in = start + 0.6 * kSpeed, outX = end - 0.5 * kSpeed;
        int mode = 0;
        if (!wanted.empty()) mode = wanted[pick(static_cast<int>(wanted.size()))];
        else if (previous >= 0) do mode = diff > 2 ? pick(5) : std::max(0, pick(7) - 2); while (mode == previous && mode);
        int part = (from - first) / 16;
        if (!layoutModes.empty()) mode = layoutModes[part % layoutModes.size()];
        bool bossPart = boss && total >= 5 && (part == total / 2 || part == total / 2 + 1);
        if (bossPart) mode = part == total / 2 ? 4 : 2; // lasers to dodge, then a chase

        // beats used by the flying and flipping modes
        int step = mode == 3 && diff > 2 && period >= 0.4 ? 1 : (mode == 1 || mode == 4) && period < 0.45 ? 4 : 2;
        std::vector<double> t;
        for (int i = from; i < to; i++)
            if ((i - first) % step == 0 && xAt(i) >= in && xAt(i) <= outX) t.push_back(xAt(i));
        if (t.size() < 3) mode = 0;
        if (bossPart) {
            if (bossStart < 0) bossStart = start;
            bossEnd = end;
        }
        if (previous >= 0) for (int y : {45, 130, 215, 290}) {
            out.obj(10, start - 30, y);
            out.obj(portals[mode], start, y);
        }
        previous = mode;
        sections.push_back({start, mode});

        if (mode == 0) {
            std::vector<double> p;
            double last = -1e9;
            for (int i = from; i < to; i++) {
                double x = xAt(i);
                float loud = grid[i].power / (average(grid, i - 16, i + 17) + 1e-9f);
                if (x < in || x > outX || x - last < minGap[diff] * kSpeed - 3) continue;
                if (loud < needed[diff] * (i % 2 && diff < 4 ? 1.5f : 1.f)) continue;
                p.push_back(x);
                last = x;
            }
            int h = 0, shape = -1, chain = 0, since = 0;
            double y = 0; // cube height at take off, above h only after an orb
            for (size_t j = 0; j < p.size(); j++) {
                double x = p[j], D = j + 1 < p.size() ? p[j + 1] - x : 1e5;
                std::vector<int> can;
                for (int to_ : {0, 30, 60, 90, 120}) {
                    if (to_ - y > 30 || (j + 1 == p.size() && to_) || (!diff && to_ > 30)) continue;
                    if (landDistance(to_ - y) + 8 <= D) can.push_back(to_);
                }
                auto spike = [&](double sx) {
                    if (std::min(y + rise(sx - x - 18), y + rise(sx - x + 18)) <= 26) return;
                    out.obj(8, sx, 15);
                };
                if (can.empty()) {
                    double next = y + rise(D);
                    if (chain >= 3 || next < 10 || next > 150 || j + 1 >= p.size()) {
                        if (j + 1 >= p.size()) break;
                        p.erase(p.begin() + j + 1);
                        j--;
                        continue;
                    }
                }
                out.taps.push_back(x);
                if (chain) out.obj(36, x, y + 15);
                if (can.empty()) {
                    for (double sx = x + 45; sx < x + D - 10; sx += 30) spike(sx);
                    y += rise(D);
                    chain++;
                    continue;
                }
                int want = pick(3); // 0 level, 1 up, 2 down
                if (want == shape) want = (want + 1) % 3;
                std::vector<int> fit;
                for (int c : can) if (want == 0 ? c == h : want == 1 ? c > h : c < h) fit.push_back(c);
                int land_h = fit.empty() ? can[pick(static_cast<int>(can.size()))] : fit[pick(static_cast<int>(fit.size()))];
                shape = want;
                double land = x + landDistance(land_h - y);
                if (land_h == 0 && y == 0) {
                    int n = diff == 0 ? 1 : 1 + pick(2);
                    if (diff > 2 && since > 5 && !pick(4)) { n = 3; since = 0; }
                    since++;
                    for (int k = 0; k < n; k++) spike(x + landDistance(0) / 2 + (k - (n - 1) / 2.0) * 30);
                } else
                    for (double sx = x + 45; sx <= (land_h ? land - 62 : land); sx += 30) spike(sx);
                if (land_h) { // solid to the ground, so there is no walking underneath
                    double right = x + D + 14;
                    for (int c = static_cast<int>((land - 40) / 30); c * 30 < right; c++)
                        for (int r = 0; r < land_h / 30; r++) out.block(c, r);
                }
                h = land_h;
                y = h;
                chain = 0;
            }
            continue;
        }

        out.taps.insert(out.taps.end(), t.begin(), t.end());
        double a0 = t.front(), z = t.back();
        if (mode == 1 || mode == 4) {
            for (int c = static_cast<int>((a0 - 60) / 30); c * 30 < end - 30; c++) { out.block(c, 3); out.block(c, 4); }
            for (size_t k = 0; k + 1 < t.size(); k++) { // a spike on the side you just left
                double mid = (t[k] + t[k + 1]) / 2;
                out.obj(8, mid, k % 2 ? 75 : 15, k % 2 ? 180 : 0);
                if (bossPart) beams.push_back({t[k] + 40, t[k + 1], k % 2 ? 75.0 : 15.0});
                if (diff > 2 && t[k + 1] - t[k] > 170) out.obj(8, mid + 30, k % 2 ? 75 : 15, k % 2 ? 180 : 0);
            }
            continue;
        }
        std::vector<double> high(t.size(), 90);
        for (size_t k = 1; k < t.size(); k++) high[k] = 90 + 30 * pick(diff > 1 ? 4 : 3) - 15;
        high.back() = 90;
        auto path = [&](double x) {
            if (x < a0) return mode == 2 ? 90.0 : 15.0;
            size_t k = 0;
            while (k + 1 < t.size() && x >= t[k + 1]) k++;
            double D = k + 1 < t.size() ? t[k + 1] - t[k] : t[k] - t[k - 1];
            double u = std::clamp(x - t[k], 0.0, D);
            if (mode == 2) return k + 1 < t.size() ? high[k] + (high[k + 1] - high[k]) * u / D : 90.0;
            if (k == 0) { double peak = (D + 105) / 2; return u < peak - 15 ? 15 + u : peak - (u - peak + 15); }
            return 90 + std::min(u, D - u);
        };
        int gap = mode == 2 ? shipGap[diff] : waveGap[diff];
        int c0 = static_cast<int>(std::ceil(start / 30));
        for (int c = c0; c * 30 < z + 60; c++) {
            double lo = 1e9, hi = -1e9;
            for (int dx = 0; dx <= 30; dx += 5) { double v = path(c * 30 + dx); lo = std::min(lo, v); hi = std::max(hi, v); }
            int ground = std::max(0, static_cast<int>(std::floor((lo - gap) / 30)));
            int roof = static_cast<int>(std::ceil((hi + gap) / 30));
            if (c * 30 < a0) roof = std::max(roof, 6);
            for (int r = 0; r < ground; r++) out.block(c, r);
            for (int r = roof; r < (c == c0 ? 11 : roof + 3); r++) out.block(c, r); // first column seals the top
            if (c * 30 <= a0) continue;
            if (mode == 2 && c % (diff > 2 ? 2 : 4) == 0) {
                out.obj(8, c * 30 + 15, ground * 30 + 15);
                out.obj(8, c * 30 + 15, roof * 30 - 15, 180);
            }
            if (mode == 3 && !ground && lo > 60) out.obj(8, c * 30 + 15, 15); // no riding the floor
        }
    }

    // ---- decoration: few colours, one huge centrepiece that stays on screen, layers of shards ----
    std::mt19937 look(lookSeed ^ static_cast<unsigned>(std::hash<std::string>{}(lookText)));
    auto any = [&](int n) { return static_cast<int>(look() % n); };
    auto has = [&](char const* w) { return lookText.find(w) != std::string::npos; };
    int id = any(9);
    for (int k = 0; k < 9; k++) {
        std::stringstream words(kThemes[k].words);
        for (std::string w; words >> w;) if (lookText.find(w) != std::string::npos) id = k;
    }
    Theme th = kThemes[id];
    out.name = th.name;
    struct Named { char const* word; int rgb[3]; };
    constexpr Named colors[] = {{"red", {255, 40, 30}}, {"orange", {255, 140, 0}}, {"yellow", {255, 230, 40}},
        {"green", {60, 255, 110}}, {"blue", {60, 160, 255}}, {"purple", {185, 90, 255}}, {"pink", {255, 95, 200}},
        {"cyan", {0, 255, 255}}};
    bool recolored = false;
    for (auto const& n : colors)
        if (has(n.word)) { recolored = true; for (int k = 0; k < 3; k++) th.accent[k] = n.rgb[k]; }
    int emblem = has("skull") ? 1596 : has("heart") ? 1587 : has("crystal") ? 3086 : has("saw") || has("gear") ? 1707
               : has("star") ? 1519 : 0;
    bool eye = has("cyclop") || has("eye") || (!emblem && (id == 0 || id == 2 || id == 4));
    if (!emblem) emblem = th.prop;
    bool light = has("cyclop") || has("white") || has("light");
    if (has("cyclop") && !recolored) { th.accent[0] = 0; th.accent[1] = th.accent[2] = 255; }
    bool calm = has("calm") || has("minimal");
    bool wild = has("crazy") || has("intense") || diff == 4;

    auto hex = [](std::string const& text, int* to) {
        if (text.size() != 7 || text[0] != '#') return false;
        long v = std::strtol(text.c_str() + 1, nullptr, 16);
        to[0] = (v >> 16) & 255; to[1] = (v >> 8) & 255; to[2] = v & 255;
        return true;
    };
    if (hex(plan.bg, th.bg)) light = false;
    hex(plan.accent, th.accent);
    bool ownGround = hex(plan.ground, th.ground), ownBody = hex(plan.body, th.body);
    int shard[3];
    bool ownShard = hex(plan.shard, shard);
    constexpr int ink[3] = {0, 0, 0}, white[3] = {255, 255, 255}, snow[3] = {226, 230, 234}, slate[3] = {105, 112, 125};
    int const* paper = light ? snow : th.bg;
    int const* mid = ownShard ? shard : light ? slate : th.accent;
    out.color(0, 1000, paper, 1);
    out.color(0, 1001, ownGround ? th.ground : ink, 1);
    out.color(0, 1002, th.accent, 1);
    out.color(0, 900, ownBody ? th.body : ink, 1);
    out.color(0, 901, th.accent, 1);
    out.color(0, 902, th.accent, 1, 1, 0.35);
    out.color(0, 903, mid, 1, 0, 0.16);
    out.color(0, 904, mid, 1, 0, 0.35);
    out.color(0, 905, ink, 1, 0, 0);
    out.color(0, 906, ink, 1, 0, 0.45);
    out.color(0, 907, white, 1);

    // any sprite stretched to w by h; z is the layer, order sorts inside it
    auto shape = [&](int obj, double x, double y, int ch, double w, double h, int order, int z, int rot = 0, int group = 0) {
        double base = obj == 497 ? 50 : obj == 236 ? 50 : 30;
        out.deco += fmt::format("1,{},2,{:.1f},3,{:.1f},21,{},22,{},24,{},25,{},128,{:.2f},129,{:.2f},6,{},96,1,121,1,64,1,67,1,20,91",
            obj, x, y, ch, ch, z, order, w / base, h / base, rot);
        if (group) out.deco += fmt::format(",57,{}", group);
        out.deco += ";";
    };

    std::map<std::string, int> channels; // a colour channel for every colour the design uses
    auto channelFor = [&](std::string const& color, float alpha) {
        int rgb[3];
        if (!hex(color, rgb)) return 901;
        auto key = color + std::to_string(static_cast<int>(alpha * 20));
        auto found = channels.find(key);
        if (found != channels.end()) return found->second;
        int ch = 920 + static_cast<int>(channels.size() % 75);
        out.color(0, ch, rgb, 1, 0, alpha);
        return channels[key] = ch;
    };
    auto draw = [&](Shape const& d, double ox, double oy, int z, int order, std::string const& groups) {
        constexpr struct { char const* name; int id; double base; } kinds[] = {{"circle", 497, 50}, {"ring", 236, 50},
            {"triangle", 331, 30}, {"square", 211, 30}, {"spike", 8, 30}, {"saw", 1707, 43}, {"skull", 1596, 30},
            {"heart", 1587, 30}, {"crystal", 3086, 30}, {"star", 1519, 15}, {"cloud", 48, 100}};
        int obj = 497;
        double base = 50;
        for (auto const& k : kinds) if (d.kind == k.name) { obj = k.id; base = k.base; }
        int ch = channelFor(d.color, d.a);
        out.deco += fmt::format("1,{},2,{:.1f},3,{:.1f},21,{},22,{},24,{},25,{},128,{:.2f},129,{:.2f},6,{},96,1,121,1,64,1,67,1,20,91",
            obj, ox + d.x, oy + d.y, ch, ch, z, order, d.w / base, d.h / base, d.r);
        if (!groups.empty()) out.deco += ",57," + groups;
        out.deco += ";";
    };

    // the centrepiece follows the player, so it is always in view
    double cx = 170, cy = 205;
    int order = 0;
    for (auto const& d : plan.center) draw(d, cx, cy, -1, ++order, "902");
    if (plan.center.empty()) {
    shape(497, cx, cy, 902, 262, 262, 1, -1, 0, 902); // soft glow
    shape(236, cx, cy, 901, 224, 224, 2, -1, 0, 902); // thin rim, mostly behind the black
    shape(497, cx, cy, 900, 206, 206, 3, -1, 0, 902);
    if (eye) {
        shape(497, cx, cy - 18, 901, 134, 112, 4, -1, 0, 902);
        shape(497, cx, cy - 30, 907, 90, 74, 5, -1, 0, 902);
        shape(497, cx, cy - 30, 900, 24, 46, 6, -1, 0, 902); // pupil
        shape(497, cx - 16, cy - 16, 907, 16, 16, 8, -1, 0, 902);
    } else {
        shape(236, cx, cy - 10, 901, 150, 150, 4, -1, 0, 902);
        shape(emblem, cx, cy - 10, 901, 90, 90, 5, -1, 0, 902);
    }
    shape(497, cx + 34, cy + 16, 906, 86, 86, 7, -1, 0, 902);
    }
    double length = size ? grid.back().time : 0;
    out.trig(901, 0, fmt::format("28,0,29,0,10,{:.0f},30,0,51,902,58,1,143,1", length + 5));

    for (auto const& cell : out.cells) {
        int c = cell.first, r = cell.second;
        double x = c * 30 + 15, y = r * 30 + 15;
        auto open = [&](int dc, int dr) { return !out.cells.count({c + dc, r + dr}); };
        out.art(211, x, y, 900, 3);
        if (open(0, 1)) out.art(468, x, y + 14, 901, 5);
        if (open(0, -1) && r > 0) out.art(468, x, y - 14, 901, 5);
        if (open(-1, 0)) out.art(468, x - 14, y, 901, 5, 1, 90);
        if (open(1, 0)) out.art(468, x + 14, y, 901, 5, 1, 90);
    }
    std::stringstream placed(out.play); // a bright sliver inside every black spike
    for (std::string e; std::getline(placed, e, ';');) {
        double sx = 0, sy = 0;
        int rot = 0;
        if (std::sscanf(e.c_str(), "1,8,2,%lf,3,%lf,6,%d", &sx, &sy, &rot) == 3)
            out.art(8, sx, sy + (rot ? 5 : -5), 901, 5, 0.5, rot);
    }

    double beat = period * kSpeed;
    for (int i = first, n = 0; i < size; i += 2, n++) {
        double x = xAt(i);
        bool loudPart = average(grid, i - 16, i + 16) > global * 1.1f;
        double tall = 150 + any(190), slim = 70 + any(80);
        shape(331, x + any(60), tall / 2, 903, slim, tall, 1, -3);                 // far shards
        tall = 60 + any(90);
        shape(331, x + 40 + any(60), tall / 2, 904, 30 + any(30), tall, 2, -3);    // near shards
        tall = 100 + any(130);
        shape(331, x + beat / 2 + any(40), tall / 2, 903, 36 + any(40), tall, 1, -3);
        if (n % 3 == 0)                                                            // drifting shards
            shape(331, x + any(90), 120 + any(190), 904, 16 + any(30), 50 + any(90), 3, -3, any(360), 900);
        if (n % 8 == 0) for (auto const& d : plan.scenery) draw(d, x, 0, -3, 8, "");
        for (int g = 0; g * 38 < beat; g++) shape(331, x + g * 38, 11, 904, 13, 22, 4, 3);
        if (n % (calm ? 10 : 6) == 3) { // glowing bubble cluster
            double bx = x + any(80), by = 215 + any(80);
            shape(497, bx, by, 902, 96, 96, 4, -1);
            shape(497, bx, by, 901, 28, 28, 5, -1);
            shape(236, bx, by, 901, 44, 44, 6, -1);
            for (int k = 0; k < 5; k++) {
                double s = 9 + any(14);
                shape(236, bx + any(90) - 45, by + any(90) - 45, 901, s, s, 7, -1);
            }
        }
        if (!calm && n % 2 == 0) out.art(1764, x + any(static_cast<int>(beat)), 50 + any(270), 901, -1, 0.3 + any(5) / 10.0);
        if (grid[i].power > global * 0.15f) {
            out.pulse(x, 901, th.accent, period * 0.6);
            out.pulse(x, 902, th.accent, period * 0.6);
            if (loudPart && !light && !calm && n % 2 == 0) out.pulse(x, 1000, th.bg, period * 0.8);
        }
        if (wild && loudPart && n % 4 == 2) out.trig(1520, x, "10,0.2,75,2,84,0");
    }
    out.trig(1346, 0, fmt::format("10,{:.0f},68,{:.0f},51,900", length + 5, length * 25));
    for (size_t s = 0; s < sections.size(); s++) {
        double x = sections[s].first;
        int mode = sections[s].second;
        out.color(x, 1000, paper, s % 2 ? 0.88 : 1);
        constexpr int enter[] = {22, 23, 24, 27};
        out.trig(enter[any(4)], x, "10,0.5");
        out.trig(1913, x, fmt::format("10,0.7,30,1,85,2,371,{}", mode == 2 || mode == 3 ? 0.85 : mode ? 1.1 : 1.0));
        out.trig(1916, x, fmt::format("28,{},29,{},10,0.7,30,1,85,2", any(4), mode ? 0 : any(3)));
        out.trig(2015, x, fmt::format("10,0.8,30,1,85,2,68,{}", calm || s % 2 == 0 ? 0 : (any(2) ? 1 : -1) * (wild ? 10 : 4)));
    }
    if (bossStart >= 0) {
        std::vector<Shape> face = plan.boss;
        if (face.empty()) {
            face = {{"circle", "accent", 0, 0, 220, 220, 1, 0}, {"triangle", "#000000", -80, 100, 60, 100, 1, -25},
                {"triangle", "#000000", 80, 100, 60, 100, 1, 25}, {"circle", "#000000", 0, 0, 190, 190, 1, 0},
                {"circle", "accent", -42, 22, 52, 34, 1, 20}, {"circle", "accent", 42, 22, 52, 34, 1, -20},
                {"circle", "#000000", -42, 20, 12, 30, 1, 0}, {"circle", "#000000", 42, 20, 12, 30, 1, 0}};
            for (int k = -2; k <= 2; k++) face.push_back({"spike", "#ffffff", k * 24.f, -45, 24, 30, 1, 180});
        }
        double bx = bossStart + 330, by = 175, length2 = (bossEnd - bossStart) / kSpeed;
        int layer = 0;
        for (auto const& d : face) draw(d, bx, by, 1, ++layer, "903");
        for (int k = 0; k < 10; k++) { // health bar that drains
            draw({"square", "#ff2030", (k - 4.5f) * 19, 0, 17, 11, 1, 0}, bx, by + 130, 3, 90, fmt::format("903.{}", 930 + k));
            out.trig(1049, bossStart + (bossEnd - bossStart) * (10 - k) / 11, fmt::format("51,{},56,0", 930 + k));
        }
        out.trig(901, bossStart, fmt::format("28,0,29,0,10,{:.2f},30,0,51,903,58,1,143,1", length2));
        int bob = 0;
        for (double x = bossStart; x < bossEnd; x += beat * 2, bob++) {
            out.trig(901, x, fmt::format("28,0,29,{},10,{:.2f},30,1,85,2,51,903", bob % 2 ? -18 : 18, period * 2));
            out.trig(1520, x, "10,0.25,75,3,84,0");
        }
        for (auto const& beam : beams) {
            float wide = static_cast<float>(beam.to - beam.from);
            double mx = beam.from + wide / 2;
            draw({"square", "#ff2030", 0, 0, wide, 34, 0.3f, 0}, mx, beam.y, 3, 1, "");
            draw({"square", "#ffffff", 0, 0, wide, 5, 0.9f, 0}, mx, beam.y, 3, 2, "");
        }
        out.trig(1007, bossStart - 200, "51,902,10,0.4,35,0");
        out.trig(1007, bossEnd + 150, "51,902,10,0.6,35,1");
        out.trig(901, bossEnd, "28,0,29,-500,10,1.2,30,2,85,2,51,903"); // defeated
        out.trig(1520, bossEnd, "10,1,75,6,84,0");
        out.pulse(bossEnd, 1000, th.accent, 0.8);
    }
    return out;
}

// deletes the same way the editor's own delete button does
void clearLayer(LevelEditorLayer* editor, int layer) {
    auto old = CCArray::create(); // holds on to each object until the delete is finished
    for (auto obj : CCArrayExt<GameObject*>(editor->m_objects))
        if (obj->m_editorLayer == layer) old->addObject(obj);
    auto ui = editor->m_editorUI;
    ui->deselectAll();
    if (old->count() == 0) return;
    ui->selectObjects(old, true);
    ui->onDeleteSelected(nullptr);
}

void alert(char const* text) {
    FLAlertLayer::create("Beat Builder", text, "OK")->show();
}

bool loadSong(LevelEditorLayer* editor, Beats& beats) {
    std::string file = editor->m_level->getAudioFileName();
    std::string path = CCFileUtils::get()->fullPathForFilename(file.c_str(), false);
    if (path.starts_with("assets/")) path = "file:///android_asset/" + path.substr(7);
    std::vector<float> flux;
    double dt = 0.01;
    if (!readOnsets(path, flux, dt)) {
        alert("I could not read the song. Pick one in the editor and make sure it is downloaded.");
        return false;
    }
    beats = findBeats(flux, dt);
    return true;
}

char const* kDesigner = R"(You are the art director for a modern Geometry Dash level. Reply with ONLY one JSON object, no markdown.
Keys: "colors": {"bg","ground","accent","body","shard"} as "#rrggbb". "modes": 6 to 16 of "cube","ship","ball","wave","spider", the gameplay sections in order.
"centerpiece", "boss", "scenery": arrays of shapes. A shape is {"s","x","y","w","h","c","a","r"}: s is circle, ring, triangle, square, spike, saw, skull, heart, crystal, star or cloud; w,h size (one block is 30); c "#rrggbb"; a opacity 0-1; r degrees. triangle is a right triangle with its vertical side on the right.
centerpiece: 20-45 shapes that together clearly draw the main subject of the request, x and y within -110..110 of its middle, listed back to front. It floats behind the player, so make it big and layered.
boss: 20-45 shapes, same coordinates, a menacing character that fits the theme, with a face.
scenery: 8-14 shapes, x 0..900, y is height above ground (0..300), background detail repeated along the level, a at most 0.35.
Use a tight palette, strong contrast and clear silhouettes. Follow the request closely.)";

Plan parsePlan(std::string const& text) {
    Plan plan;
    auto parsed = matjson::parse(text);
    if (!parsed) return plan;
    matjson::Value const json = parsed.unwrap();
    auto color = [&](char const* key) { return json["colors"][key].asString().unwrapOr(""); };
    plan.bg = color("bg");
    plan.ground = color("ground");
    plan.accent = color("accent");
    plan.body = color("body");
    plan.shard = color("shard");
    auto modes = json["modes"].asArray();
    if (modes.isOk()) for (auto const& item : modes.unwrap()) {
        auto name = item.asString().unwrapOr("");
        constexpr char const* names[] = {"cube", "ball", "ship", "wave", "spider"};
        for (int m = 0; m < 5; m++) if (name == names[m]) plan.modes.push_back(m);
    }
    auto read = [&](char const* key, std::vector<Shape>& into) {
        auto list = json[key].asArray();
        if (!list.isOk()) return;
        for (auto const& item : list.unwrap()) {
            if (into.size() >= 60) break;
            auto num = [&](char const* k, double fallback) { return static_cast<float>(item[k].asDouble().unwrapOr(fallback)); };
            into.push_back({item["s"].asString().unwrapOr("circle"), item["c"].asString().unwrapOr("accent"),
                num("x", 0), num("y", 0), std::clamp(num("w", 30), 2.f, 400.f), std::clamp(num("h", 30), 2.f, 400.f),
                std::clamp(num("a", 1), 0.f, 1.f), static_cast<int>(num("r", 0))});
        }
    };
    read("centerpiece", plan.center);
    read("boss", plan.boss);
    read("scenery", plan.scenery);
    return plan;
}

// lookOnly keeps the gameplay and only swaps the decoration
void runBuilder(LevelEditorLayer* editor, int diff, std::string const& style, std::string const& design, bool boss, bool lookOnly) {
    auto mod = Mod::get();
    if (lookOnly) {
        bool built = false;
        for (auto obj : CCArrayExt<GameObject*>(editor->m_objects))
            if (obj->m_editorLayer == kPlayLayer) built = true;
        if (!built) return alert("Build a level first, then you can restyle it.");
        diff = static_cast<int>(mod->getSavedValue<int64_t>("built", diff));
        boss = mod->getSavedValue<bool>("built-boss", false);
    }
    Beats beats;
    if (!loadSong(editor, beats)) return;
    auto settings = editor->m_levelSettings;
    settings->m_startSpeed = Speed::Normal;
    settings->m_startMode = 0;
    auto fresh = static_cast<unsigned>(std::random_device{}() ^ std::chrono::steady_clock::now().time_since_epoch().count());
    auto seed = lookOnly ? static_cast<unsigned>(mod->getSavedValue<int64_t>("seed", 1)) : fresh;
    std::string layout = lookOnly ? mod->getSavedValue<std::string>("layout", "") : style;
    Plan plan = parsePlan(design);
    auto modes = lookOnly ? parsePlan(mod->getSavedValue<std::string>("layout-design", "")).modes : plan.modes;
    auto out = generate(beats, diff, layout, style, settings->m_songOffset, seed, fresh, plan, modes, boss);
    if (out.taps.empty()) return alert("I did not find a beat in this song.");
    if (!lookOnly) {
        clearLayer(editor, kPlayLayer);
        editor->createObjectsFromString(out.play, true, true);
        mod->setSavedValue("built", static_cast<int64_t>(diff));
        mod->setSavedValue("built-boss", boss);
        mod->setSavedValue("seed", static_cast<int64_t>(seed));
        mod->setSavedValue("layout", layout);
        mod->setSavedValue("layout-design", design);
    }
    clearLayer(editor, kDecoLayer);
    editor->createObjectsFromString(out.deco, true, true);
    Notification::create(fmt::format("Done! {} taps at {:.0f} BPM", out.taps.size(), beats.bpm), NotificationIcon::Success)->show();
}
} // namespace

class BuilderPopup : public Popup {
protected:
    LevelEditorLayer* m_editor = nullptr;
    CCLabelBMFont* m_choice = nullptr;
    CCLabelBMFont* m_status = nullptr;
    TextInput* m_style = nullptr;
    async::TaskHolder<web::WebResponse> m_request; // stops by itself if the popup closes
    int m_diff = 1;
    bool m_boss = false;
    bool m_busy = false;

    void choose(int diff) {
        constexpr char const* names[] = {"Easy", "Normal", "Hard", "Insane", "Demon"};
        m_diff = std::clamp(diff, 0, 4);
        m_choice->setString(fmt::format("Difficulty: {}", names[m_diff]).c_str());
        Mod::get()->setSavedValue("difficulty", static_cast<int64_t>(m_diff));
    }

    void button(char const* text, float scale, CCPoint pos, std::function<void()> action) {
        auto sprite = ButtonSprite::create(text);
        sprite->setScale(scale);
        auto item = CCMenuItemExt::createSpriteExtra(sprite, [action](CCMenuItemSpriteExtra*) { action(); });
        m_buttonMenu->addChildAtPosition(item, Anchor::Center, pos);
    }

    CCLabelBMFont* label(char const* text, char const* font, float scale, CCPoint pos) {
        auto node = CCLabelBMFont::create(text, font);
        node->setScale(scale);
        m_mainLayer->addChildAtPosition(node, Anchor::Center, pos);
        return node;
    }

    void apply(bool lookOnly) {
        if (m_busy) return;
        std::string style = m_style->getString();
        Mod::get()->setSavedValue("style", style);
        auto key = Mod::get()->getSavedValue<std::string>("ai-key", "");
        if (key.empty() || style.empty()) { // no AI: built-in themes
            runBuilder(m_editor, m_diff, style, "", m_boss, lookOnly);
            return;
        }
        m_busy = true;
        m_status->setString("The AI is designing... keep this open");
        auto message = matjson::makeObject({{"role", "user"}, {"content", "Level request: " + style}});
        auto body = matjson::makeObject({{"model", "claude-sonnet-5-6"}, {"max_tokens", 16000},
            {"system", kDesigner}, {"messages", std::vector<matjson::Value>{message}}});
        web::WebRequest request;
        request.header("x-api-key", key);
        request.header("anthropic-version", "2023-06-01");
        request.bodyJSON(body);
        m_request.spawn(request.post("https://api.anthropic.com/v1/messages"),
            [this, lookOnly](web::WebResponse response) { this->designed(response, lookOnly); });
    }

    void designed(web::WebResponse const& response, bool lookOnly) {
        m_busy = false;
        m_status->setString("");
        auto parsed = response.json();
        matjson::Value const json = parsed.isOk() ? parsed.unwrap() : matjson::Value();
        if (!response.ok()) {
            auto why = json["error"]["message"].asString().unwrapOr("Check your internet.");
            alert(fmt::format("The AI request failed ({}). {}", response.code(), why).c_str());
            return;
        }
        std::string text;
        auto blocks = json["content"].asArray();
        if (blocks.isOk()) for (auto const& block : blocks.unwrap())
            if (block["type"].asString().unwrapOr("") == "text") text += block["text"].asString().unwrapOr("");
        auto a = text.find('{'), b = text.rfind('}');
        if (a == std::string::npos || b == std::string::npos || b < a) return alert("The AI sent no design. Try again.");
        auto design = text.substr(a, b - a + 1);
        if (parsePlan(design).center.empty()) return alert("The AI design came out incomplete. Try again.");
        runBuilder(m_editor, m_diff, m_style->getString(), design, m_boss, lookOnly);
    }

    bool init(LevelEditorLayer* editor) {
        if (!Popup::init(420.f, 290.f)) return false;
        m_editor = editor;
        this->setTitle("Beat Builder 6");

        constexpr char const* names[] = {"Easy", "Normal", "Hard", "Insane", "Demon"};
        for (int i = 0; i < 5; i++)
            this->button(names[i], 0.6f, {(i - 2) * 76.f, 90.f}, [this, i] { this->choose(i); });
        m_choice = this->label("", "bigFont.fnt", 0.4f, {0.f, 65.f});
        this->choose(static_cast<int>(Mod::get()->getSavedValue<int64_t>("difficulty", 1)));

        m_style = TextInput::create(340.f, "Describe your level");
        m_style->setMaxCharCount(300);
        m_style->setString(Mod::get()->getSavedValue<std::string>("style", ""));
        m_mainLayer->addChildAtPosition(m_style, Anchor::Center, {0.f, 30.f});

        m_boss = Mod::get()->getSavedValue<bool>("boss", false);
        auto toggle = CCMenuItemExt::createTogglerWithStandardSprites(0.7f, [this](CCMenuItemToggler* box) {
            m_boss = !box->isToggled(); // the box flips after this runs
            Mod::get()->setSavedValue("boss", m_boss);
        });
        toggle->toggle(m_boss);
        m_buttonMenu->addChildAtPosition(toggle, Anchor::Center, {-55.f, -10.f});
        this->label("Boss fight", "bigFont.fnt", 0.5f, {20.f, -10.f});

        this->button("Build level", 0.8f, {-85.f, -52.f}, [this] { this->apply(false); });
        this->button("Redecorate", 0.8f, {85.f, -52.f}, [this] { this->apply(true); });
        this->button("Paste AI key", 0.6f, {0.f, -90.f}, [this] {
            std::string key = geode::utils::clipboard::read();
            std::erase_if(key, [](unsigned char c) { return std::isspace(c); });
            if (!key.starts_with("sk-ant-")) return alert("Copy your Claude API key first, then press this.");
            Mod::get()->setSavedValue("ai-key", key);
            m_status->setString("AI key saved on this device");
        });
        bool hasKey = !Mod::get()->getSavedValue<std::string>("ai-key", "").empty();
        m_status = this->label(hasKey ? "AI is on" : "No AI key: using built-in themes", "chatFont.fnt", 0.65f, {0.f, -118.f});
        return true;
    }

public:
    static BuilderPopup* create(LevelEditorLayer* editor) {
        auto popup = new BuilderPopup();
        if (popup->init(editor)) {
            popup->autorelease();
            return popup;
        }
        delete popup;
        return nullptr;
    }
};

class $modify(BeatBuilderPause, EditorPauseLayer) {
    bool init(LevelEditorLayer* editor) {
        if (!EditorPauseLayer::init(editor)) return false;
        auto sprite = ButtonSprite::create("Beat Builder");
        sprite->setScale(0.7f);
        auto item = CCMenuItemExt::createSpriteExtra(sprite, [editor](CCMenuItemSpriteExtra*) {
            BuilderPopup::create(editor)->show();
        });
        auto menu = CCMenu::create();
        menu->addChild(item);
        auto size = CCDirector::get()->getWinSize();
        menu->setPosition({size.width / 2, size.height - 22});
        this->addChild(menu, 20);
        return true;
    }
};
