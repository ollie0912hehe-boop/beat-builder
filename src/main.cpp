#include <Geode/Geode.hpp>
#include <Geode/modify/EditorPauseLayer.hpp>
#include <Geode/ui/TextInput.hpp>

using namespace geode::prelude;

namespace {
constexpr double kSpeed = 311.58;   // level units per second at 1x speed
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

// ---- level generator: the level is built around the cube's path ----
constexpr double kJumpV = 603.7, kGravity = 2794; // cube physics at 1x speed

double rise(double d) { double t = d / kSpeed; return kJumpV * t - kGravity * t * t / 2; }
double landDistance(double dh) { return kSpeed * (kJumpV + std::sqrt(kJumpV * kJumpV - 2 * kGravity * dh)) / kGravity; }

struct Theme { char const* name; int bg[3], ground[3], accent[3], alt[3], body[3]; int prop, sky; };
constexpr Theme kThemes[] = {
    {"Neon", {14, 8, 45}, {25, 12, 70}, {0, 255, 255}, {255, 0, 200}, {30, 20, 70}, 236, 1764},
    {"Jolly", {70, 165, 255}, {60, 190, 120}, {255, 255, 255}, {255, 210, 60}, {255, 100, 165}, 1587, 48},
    {"Demon", {50, 0, 0}, {20, 0, 0}, {255, 35, 20}, {255, 135, 0}, {25, 0, 0}, 1596, 1707},
    {"Ice", {25, 80, 150}, {70, 140, 210}, {230, 250, 255}, {110, 215, 255}, {35, 70, 125}, 3086, 1764},
    {"Galaxy", {18, 5, 48}, {40, 10, 85}, {195, 135, 255}, {255, 185, 255}, {35, 12, 70}, 1519, 1519},
};

Theme makeTheme(std::string text, double bpm) {
    for (auto& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    auto has = [&](std::initializer_list<char const*> words) {
        for (auto w : words) if (text.find(w) != std::string::npos) return true;
        return false;
    };
    int id = bpm >= 145 ? 2 : bpm < 110 ? 3 : static_cast<int>(bpm) % 2 ? 4 : 0; // auto pick
    if (has({"neon", "cyber", "tech"})) id = 0;
    if (has({"happy", "jolly", "fun", "christmas", "candy", "cute"})) id = 1;
    if (has({"demon", "hell", "evil", "dark", "scary", "fire"})) id = 2;
    if (has({"ice", "snow", "winter", "chill", "calm"})) id = 3;
    if (has({"space", "galaxy", "star"})) id = 4;
    Theme theme = kThemes[id];
    struct Color { char const* word; int rgb[3]; };
    constexpr Color colors[] = {{"red", {255, 35, 20}}, {"orange", {255, 140, 0}}, {"yellow", {255, 230, 40}},
        {"green", {60, 255, 110}}, {"blue", {50, 150, 255}}, {"purple", {180, 90, 255}}, {"pink", {255, 90, 200}}};
    for (auto const& c : colors)
        if (has({c.word})) for (int k = 0; k < 3; k++) theme.accent[k] = c.rgb[k];
    return theme;
}

struct Out {
    std::string play, deco;
    std::vector<double> taps;
    void solid(int id, double x, double y, int channel) {
        play += fmt::format("1,{},2,{:.1f},3,{:.1f},20,90", id, x, y);
        if (channel) play += fmt::format(",21,{}", channel);
        play += ";";
    }
    void art(int id, double x, double y, int channel, int z, double scale = 1, int rot = 0, int group = 0) {
        deco += fmt::format("1,{},2,{:.1f},3,{:.1f},21,{},22,{},24,{},32,{:.2f},6,{},121,1,20,91",
            id, x, y, channel, channel, z, scale, rot);
        if (group) deco += fmt::format(",57,{}", group);
        deco += ";";
    }
    void color(double x, int channel, int const* c, double boost, int blend = 0, double alpha = 1) {
        deco += fmt::format("1,899,2,{:.1f},3,405,7,{},8,{},9,{},10,0.4,23,{},17,{},35,{:.2f},20,91;", x,
            std::min(255, int(c[0] * boost)), std::min(255, int(c[1] * boost)), std::min(255, int(c[2] * boost)),
            channel, blend, alpha);
    }
    void pulse(double x, int channel, int const* c, double fade) {
        deco += fmt::format("1,1006,2,{:.1f},3,435,7,{},8,{},9,{},45,0,46,0.03,47,{:.2f},51,{},52,0,20,91;",
            x, std::min(255, c[0] + 90), std::min(255, c[1] + 90), std::min(255, c[2] + 90), fade, channel);
    }
};

Out generate(Beats const& song, int diff, Theme const& th, double offset) {
    constexpr double minGap[] = {1.7, 0.9, 0.6, 0.45, 0.23};
    constexpr float needed[] = {1.0f, 0.8f, 0.7f, 0.55f, 0.4f};
    auto const& grid = song.grid; // half beats
    int size = static_cast<int>(grid.size());
    float global = average(grid, 0, size);
    auto energy = [&](int i) { return average(grid, i / 32 * 32, i / 32 * 32 + 32) / (global + 1e-9f); };

    struct Pick { double x; float loud; int i; bool drop; };
    std::vector<Pick> picks;
    double last = -10;
    for (int i = 0; i < size; i++) {
        auto [t, power] = grid[i];
        if (t < offset + 1.5 || t - last < minGap[diff] - 0.005 || power <= global * 0.15f) continue;
        float loud = power / average(grid, i - 16, i + 17);
        float e = energy(i);
        float need = needed[diff] * (i % 2 ? 1.6f : 1.f) * (e > 1.12f ? 0.75f : e < 0.8f ? 1.3f : 1.f);
        if (loud < need) continue;
        picks.push_back({(t - offset) * kSpeed, loud, i, e > 1.12f});
        last = t;
    }

    Out out;
    double h = 0;      // cube height at take off
    bool orb = false;  // true when this tap happens in mid air
    int chain = 0;     // orbs in a row, capped so small timing errors cannot pile up
    for (size_t j = 0; j < picks.size(); j++) {
        double x = picks[j].x;
        float loud = picks[j].loud;
        int i = picks[j].i;
        bool drop = picks[j].drop;
        double D = 0;
        std::vector<int> options; // platform heights the cube can land on, high to low
        while (true) {
            D = j + 1 == picks.size() ? 600 : picks[j + 1].x - x;
            int base = static_cast<int>(h / 30) * 30;
            options.clear();
            for (int dy : {30, 0, -30, -60}) {
                int to = base + dy;
                if (to < 0 || to > (diff ? 120 : 30) || to - h > 40) continue;
                if (landDistance(to - h) + 6 <= D) options.push_back(to);
            }
            double y = h + rise(D);
            if (!options.empty() || (chain < 3 && y >= 10 && y <= 150) || j + 1 >= picks.size()) break;
            picks.erase(picks.begin() + j + 1); // too fast to be possible
        }
        out.taps.push_back(x);
        if (orb) {
            out.solid(36, x, h + 15, 0);
            out.art(236, x, h + 15, 902, 3, 0.9);
        }
        auto spike = [&](double sx) { // only where the path clears it
            if (std::min(h + rise(sx - x - 18), h + rise(sx - x + 18)) <= 24) return;
            out.solid(8, sx, 15, 901);
            out.art(503, sx, 10, 902, 3);
        };
        if (options.empty()) {
            for (double sx = x + 45; sx < x + D - 10; sx += 30) if (diff > 1) spike(sx);
            h = std::max(0.0, h + rise(D));
            orb = true;
            chain++;
            continue;
        }
        int style = (i / 32) % 3; // ground run, stairs, mixed: changes every 16 beats
        int to = style == 0 ? options.back()
               : style == 1 ? (h < 90 ? options.front() : options.back())
               : options[(j * 7 + i) % options.size()];
        double land = x + landDistance(to - h), left = land - 40;
        if (to == 0 && h == 0) {
            int n = diff == 0 ? 1 : diff == 1 ? (loud > 1.5f ? 2 : 1) : diff == 2 ? (drop && loud > 2 ? 3 : loud > 1.4f ? 2 : 1)
                  : diff == 3 ? (drop ? 3 : 2) : 3;
            for (int k = 0; k < n; k++) spike(x + 67 + (k - (n - 1) / 2.0) * 30);
        } else {
            for (double sx = x + 45; sx <= (to ? left - 16 : x + 105); sx += 30) spike(sx);
        }
        if (to > 0) {
            double right = j + 1 == picks.size() ? land + 200 : x + D + 14;
            int n = 0;
            for (double bx = left + 15; bx - 15 < right; bx += 30, n++) {
                out.solid(1, bx, to - 15, 900);
                out.art(211, bx, to - 15, 900, 3);
                out.art(468, bx, to - 1, 901, 5);
                out.art(503, bx, to + 10, 902, 3);
                if (n % 2 == 0)
                    for (int y = to - 45; y > 0; y -= 30) out.art(468, bx, y, 904, 1, 1, 90);
                if (n % 3 == 1 && to >= 60) out.art(th.prop, bx, to - 45, 904, 1, 0.8);
            }
        }
        h = to;
        orb = false;
        chain = 0;
    }

    // decoration and triggers that follow the music
    double period = 60 / song.bpm;
    for (auto [channel, c] : std::initializer_list<std::pair<int, int const*>>{
             {900, th.body}, {901, th.accent}, {904, th.alt}, {1002, th.accent}})
        out.color(0, channel, c, 1);
    out.color(0, 902, th.accent, 1, 1, 0.55);
    out.color(0, 903, th.alt, 1, 1, 0.18);
    double length = size ? grid.back().time : 0;
    out.deco += fmt::format("1,1346,2,0,3,465,10,{:.0f},68,{:.0f},51,900,20,91;", length, length * 25);
    bool wasDrop = false;
    for (int i = 0; i < size; i += 2) {
        double x = (grid[i].time - offset) * kSpeed;
        if (x < 0) continue;
        bool drop = energy(i) > 1.12f;
        out.art(th.sky, x, 290 + (i * 37) % 70, i % 4 ? 901 : 904, -1, 0.7 + (i % 3) * 0.35);
        if (i % 4 == 0) out.art(503, x, 15, 902, 1, 1.5);
        if (i % 8 == 0) out.art(th.prop, x + 90, 175 + (i % 16) * 4, 903, -3, 4);
        if (i % 16 == 0) out.art(1019, x, 210, 903, -3, 1.6, 0, 900);
        if (i % 32 == 0 || drop != wasDrop) {
            out.color(x, 1000, th.bg, drop ? 1.5 : 1);
            out.color(x, 1001, th.ground, drop ? 1.3 : 1);
            out.deco += fmt::format("1,{},2,{:.1f},3,495,20,91;", drop ? 27 : 23, x);
            out.deco += fmt::format("1,1913,2,{:.1f},3,525,10,0.6,30,1,85,2,371,{},20,91;", x, drop ? 0.9 : 1.0);
            if (drop && !wasDrop) out.deco += fmt::format("1,1520,2,{:.1f},3,555,10,0.35,75,3,84,0,20,91;", x);
            wasDrop = drop;
        }
        if (grid[i].power > global * 0.15f) {
            out.pulse(x, 902, th.accent, period * 0.6);
            if (drop && i % 4 == 0) out.pulse(x, 1000, th.bg, period * 0.8);
        }
    }
    return out;
}

void clearLayer(LevelEditorLayer* editor, int layer) {
    std::vector<GameObject*> old;
    for (auto obj : CCArrayExt<GameObject*>(editor->m_objects))
        if (obj->m_editorLayer == layer) old.push_back(obj);
    editor->m_editorUI->deselectAll();
    for (auto obj : old) editor->removeObject(obj, true);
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

// lookOnly keeps the gameplay and only swaps the decoration
void runBuilder(LevelEditorLayer* editor, int diff, std::string const& style, bool lookOnly) {
    if (lookOnly) {
        bool built = false;
        for (auto obj : CCArrayExt<GameObject*>(editor->m_objects))
            if (obj->m_editorLayer == kPlayLayer) built = true;
        if (!built) return alert("Build a level first, then you can restyle it.");
        diff = static_cast<int>(Mod::get()->getSavedValue<int64_t>("built", diff));
    }
    Beats beats;
    if (!loadSong(editor, beats)) return;
    auto settings = editor->m_levelSettings;
    settings->m_startSpeed = Speed::Normal;
    settings->m_startMode = 0;
    auto theme = makeTheme(style, beats.bpm);
    auto out = generate(beats, diff, theme, settings->m_songOffset);
    if (out.taps.empty()) return alert("I did not find a beat in this song.");
    if (!lookOnly) {
        clearLayer(editor, kPlayLayer);
        editor->createObjectsFromString(out.play, true, true);
        Mod::get()->setSavedValue("built", static_cast<int64_t>(diff));
    }
    clearLayer(editor, kDecoLayer);
    editor->createObjectsFromString(out.deco, true, true);
    Notification::create(
        fmt::format("{} style, {} taps at {:.0f} BPM", theme.name, out.taps.size(), beats.bpm),
        NotificationIcon::Success
    )->show();
}
} // namespace

class BuilderPopup : public Popup {
protected:
    LevelEditorLayer* m_editor = nullptr;
    CCLabelBMFont* m_choice = nullptr;
    TextInput* m_style = nullptr;
    int m_diff = 1;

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

    void apply(bool lookOnly) {
        std::string style = m_style->getString();
        Mod::get()->setSavedValue("style", style);
        runBuilder(m_editor, m_diff, style, lookOnly);
    }

    bool init(LevelEditorLayer* editor) {
        if (!Popup::init(400.f, 250.f)) return false;
        m_editor = editor;
        this->setTitle("Beat Builder 2");

        constexpr char const* names[] = {"Easy", "Normal", "Hard", "Insane", "Demon"};
        for (int i = 0; i < 5; i++)
            this->button(names[i], 0.6f, {(i - 2) * 74.f, 60.f}, [this, i] { this->choose(i); });

        m_choice = CCLabelBMFont::create("", "bigFont.fnt");
        m_choice->setScale(0.45f);
        m_mainLayer->addChildAtPosition(m_choice, Anchor::Center, {0.f, 30.f});
        this->choose(static_cast<int>(Mod::get()->getSavedValue<int64_t>("difficulty", 1)));

        m_style = TextInput::create(300.f, "Style (empty = auto)");
        m_style->setString(Mod::get()->getSavedValue<std::string>("style", ""));
        m_mainLayer->addChildAtPosition(m_style, Anchor::Center, {0.f, -5.f});

        auto hint = CCLabelBMFont::create("Try: happy and jolly, demon red, ice, galaxy, neon", "chatFont.fnt");
        hint->setScale(0.7f);
        m_mainLayer->addChildAtPosition(hint, Anchor::Center, {0.f, -35.f});

        this->button("Build level", 0.8f, {-85.f, -75.f}, [this] { this->apply(false); });
        this->button("Redecorate", 0.8f, {85.f, -75.f}, [this] { this->apply(true); });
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
