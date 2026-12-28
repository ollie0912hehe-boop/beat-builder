#include <Geode/Geode.hpp>
#include <Geode/modify/EditorPauseLayer.hpp>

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

std::string object(int id, double x, int y, int layer) {
    return fmt::format("1,{},2,{:.1f},3,{},20,{};", id, x, y, layer);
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

void buildLevel(LevelEditorLayer* editor, int diff) {
    Beats beats;
    if (!loadSong(editor, beats)) return;
    constexpr double minGap[] = {1.7, 0.9, 0.65, 0.46, 0.45};
    constexpr float needed[] = {1.0f, 0.8f, 0.7f, 0.55f, 0.4f};

    auto settings = editor->m_levelSettings;
    settings->m_startSpeed = Speed::Normal;
    settings->m_startMode = 0;
    double offset = settings->m_songOffset;

    struct Jump { double time; int size; };
    std::vector<Jump> jumps;
    auto const& grid = beats.grid;
    float floor = average(grid, 0, grid.size()) * 0.15f;
    double last = -10;
    for (int i = 0; i < static_cast<int>(grid.size()); i++) {
        auto [t, power] = grid[i];
        if (t < offset + 1.5 || t - last < minGap[diff] - 0.005 || power <= floor) continue;
        float loud = power / average(grid, i - 16, i + 17);
        if (loud < needed[diff] * (i % 2 ? 1.6f : 1.f)) continue; // off beats must hit harder
        int size = 1;
        if (diff == 1 && loud > 1.5f) size = 2;
        if (diff == 2) size = (loud > 2.3f && i % 8 == 0) ? 3 : loud > 1.4f ? 2 : 1;
        if (diff == 3) size = loud > 1.4f ? 3 : 2;
        if (diff == 4) size = 3;
        jumps.push_back({t, size});
        last = t;
    }
    if (jumps.empty()) return alert("I did not find a beat in this song.");

    clearLayer(editor, kPlayLayer);
    clearLayer(editor, kDecoLayer);
    std::string level;
    for (size_t j = 0; j < jumps.size(); j++) {
        double x = (jumps[j].time - offset) * kSpeed; // player is here on the beat
        bool roomy = j + 1 == jumps.size() || jumps[j + 1].time - jumps[j].time > 1.2;
        if (roomy && j % 3 == 0) {
            for (int k = 0; k < 3; k++) level += object(1, x + 110 + k * 30, 15, kPlayLayer);
        } else {
            // centred half a jump ahead, so you clear it by jumping on the beat
            for (int k = 0; k < jumps[j].size; k++)
                level += object(8, x + 65 + (k - (jumps[j].size - 1) / 2.0) * 30, 15, kPlayLayer);
        }
    }
    editor->createObjectsFromString(level, true, true);
    Notification::create(
        fmt::format("Built {} jumps at {:.1f} BPM", jumps.size(), beats.bpm),
        NotificationIcon::Success
    )->show();
}

void decorateLevel(LevelEditorLayer* editor) {
    std::vector<float> xs;
    for (auto obj : CCArrayExt<GameObject*>(editor->m_objects))
        if (obj->m_editorLayer == kPlayLayer) xs.push_back(obj->getPositionX());
    if (xs.empty()) return alert("Build a level first, then decorate it.");
    std::sort(xs.begin(), xs.end());

    Beats beats;
    if (!loadSong(editor, beats)) return;
    clearLayer(editor, kDecoLayer);
    std::string deco;

    float lastX = -1000;
    int n = 0;
    for (float x : xs) {
        if (x - lastX < 100) continue; // one decoration set per obstacle
        lastX = x;
        constexpr int heights[] = {60, 45, 30};
        deco += object(15 + n % 3, x - 80, heights[n % 3], kDecoLayer);
        deco += object(41, x, 195, kDecoLayer);
        deco += object(41, x, 225, kDecoLayer);
        n++;
    }

    constexpr int colors[4][3] = {{60, 20, 120}, {0, 70, 150}, {140, 15, 90}, {0, 100, 95}};
    double offset = editor->m_levelSettings->m_songOffset;
    double period = 60 / beats.bpm;
    float floor = average(beats.grid, 0, beats.grid.size()) * 0.15f;
    for (size_t i = 0; i < beats.grid.size(); i += 2) { // every full beat
        double x = (beats.grid[i].time - offset) * kSpeed;
        if (x < 0) continue;
        auto c = colors[(i / 32) % 4]; // new colour every 16 beats
        if (i % 32 == 0) {
            for (int channel : {1000, 1001}) { // background, ground
                deco += fmt::format("1,899,2,{:.1f},3,{},7,{},8,{},9,{},10,0.5,23,{},35,1,20,{};",
                    x, channel == 1000 ? 315 : 345, c[0], c[1], c[2], channel, kDecoLayer);
            }
        }
        if (beats.grid[i].power > floor) {
            deco += fmt::format("1,1006,2,{:.1f},3,375,7,{},8,{},9,{},45,0,46,0.03,47,{:.2f},51,1000,52,0,20,{};",
                x, c[0] + 70, c[1] + 70, c[2] + 70, period * 0.6, kDecoLayer);
        }
    }
    editor->createObjectsFromString(deco, true, true);
    Notification::create("Decorated to the beat", NotificationIcon::Success)->show();
}
} // namespace

class BuilderPopup : public Popup {
protected:
    LevelEditorLayer* m_editor = nullptr;
    CCLabelBMFont* m_choice = nullptr;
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

    bool init(LevelEditorLayer* editor) {
        if (!Popup::init(400.f, 220.f)) return false;
        m_editor = editor;
        this->setTitle("Beat Builder");

        constexpr char const* names[] = {"Easy", "Normal", "Hard", "Insane", "Demon"};
        for (int i = 0; i < 5; i++)
            this->button(names[i], 0.6f, {(i - 2) * 74.f, 40.f}, [this, i] { this->choose(i); });

        m_choice = CCLabelBMFont::create("", "bigFont.fnt");
        m_choice->setScale(0.45f);
        m_mainLayer->addChildAtPosition(m_choice, Anchor::Center, {0.f, 5.f});
        this->choose(static_cast<int>(Mod::get()->getSavedValue<int64_t>("difficulty", 1)));

        this->button("Build level", 0.8f, {-85.f, -40.f}, [this] { buildLevel(m_editor, m_diff); });
        this->button("Auto decorate", 0.8f, {85.f, -40.f}, [this] { decorateLevel(m_editor); });

        auto hint = CCLabelBMFont::create("Uses the song set in this level", "chatFont.fnt");
        hint->setScale(0.7f);
        m_mainLayer->addChildAtPosition(hint, Anchor::Center, {0.f, -82.f});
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
