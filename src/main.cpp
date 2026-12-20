// Smooth Restart
// Geometry Dash plays level songs as FMOD streams. Opening or seeking a stream
// for a long song can stall the game on every restart. While a level is open,
// this mod hands the game a fully decoded copy of the song instead, and keeps
// that copy alive between attempts.
#include <Geode/Geode.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/FMODAudioEngine.hpp>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

using namespace geode::prelude;

namespace {
    using Clock = std::chrono::steady_clock;
    double msSince(Clock::time_point t) {
        return std::chrono::duration<double, std::milli>(Clock::now() - t).count();
    }

    // ---- song cache ------------------------------------------------------
    struct Entry {
        std::string key;
        FMOD::Sound* sound = nullptr;
    };
    constexpr size_t MAX_SONGS = 2;            // level song + practice song
    constexpr size_t MIN_BYTES = 300 * 1024;   // smaller files are quick anyway

    std::recursive_mutex g_lock;
    std::vector<Entry> g_cache;     // oldest first
    int g_songScope = 0;            // >0 while the game is (re)starting a level
    thread_local bool t_bypass = false;

    struct Bypass {
        bool old = t_bypass;
        Bypass() { t_bypass = true; }
        ~Bypass() { t_bypass = old; }
    };
    struct SongScope {
        SongScope() { ++g_songScope; }
        ~SongScope() { --g_songScope; }
    };

    // Releasing an FMOD sound also stops every channel playing it. When we keep
    // a sound alive we still have to do that part.
    void stopChannelsPlaying(FMOD::Sound* sound) {
        FMOD::System* system = nullptr;
        if (sound->getSystemObject(&system) != FMOD_OK || !system) return;
        for (int i = 0; i < 4096; i++) {
            FMOD::Channel* channel = nullptr;
            if (system->getChannel(i, &channel) != FMOD_OK) break;
            FMOD::Sound* current = nullptr;
            if (channel && channel->getCurrentSound(&current) == FMOD_OK && current == sound) {
                channel->stop();
            }
        }
    }

    bool isOurs(FMOD::Sound* sound) {
        std::lock_guard lock(g_lock);
        return std::any_of(g_cache.begin(), g_cache.end(), [&](Entry const& e) { return e.sound == sound; });
    }

    constexpr FMOD_MODE IN_MEMORY = FMOD_OPENMEMORY | FMOD_OPENMEMORY_POINT;

    // Identifies a song. Empty means "not a song we handle".
    std::string songKey(char const* name, FMOD_MODE mode, FMOD_CREATESOUNDEXINFO* exinfo) {
        if (mode & IN_MEMORY) {
            if (!exinfo || exinfo->length < MIN_BYTES) return "";
            uint64_t hash = 1469598103934665603ull;
            for (unsigned int i = 0; i < exinfo->length; i += 97) {
                hash = (hash ^ static_cast<unsigned char>(name[i])) * 1099511628211ull;
            }
            return fmt::format("memory:{}:{:x}", exinfo->length, hash);
        }
        std::error_code ec;
        std::filesystem::path file(reinterpret_cast<char8_t const*>(name)); // FMOD paths are UTF-8
        auto size = std::filesystem::file_size(file, ec);
        if (ec) { log::info("Skipped {}: {}", name, ec.message()); return ""; }
        if (size < MIN_BYTES) return "";
        auto mtime = std::filesystem::last_write_time(file, ec);
        return fmt::format("{}:{}:{}", name, size, mtime.time_since_epoch().count());
    }

    // Returns a decoded copy of the song, or nullptr to let the game do its own thing.
    FMOD::Sound* decodedSong(FMOD::System* system, char const* name, FMOD_MODE mode, FMOD_CREATESOUNDEXINFO* exinfo) {
        auto key = songKey(name, mode, exinfo);
        if (key.empty()) return nullptr;

        std::lock_guard lock(g_lock);
        auto it = std::find_if(g_cache.begin(), g_cache.end(), [&](Entry const& e) { return e.key == key; });
        if (it != g_cache.end()) {
            std::rotate(it, it + 1, g_cache.end()); // mark as most recently used
            return g_cache.back().sound;
        }

        Bypass bypass;
        auto start = Clock::now();

        // How big would it be once decoded? (an estimate is enough here)
        FMOD::Sound* info = nullptr;
        auto result = system->createSound(name, (mode & IN_MEMORY) | FMOD_CREATESTREAM | FMOD_OPENONLY, exinfo, &info);
        if (result != FMOD_OK || !info) {
            log::warn("Could not inspect {} (FMOD error {})", key, static_cast<int>(result));
            return nullptr;
        }
        unsigned int lengthMs = 0;
        float frequency = 44100.f;
        int channels = 2;
        info->getLength(&lengthMs, FMOD_TIMEUNIT_MS);
        info->getDefaults(&frequency, nullptr);
        info->getFormat(nullptr, nullptr, &channels, nullptr);
        info->release();
        double mb = lengthMs / 1000.0 * frequency * channels * 2 / (1024.0 * 1024.0);
        if (mb > static_cast<double>(Mod::get()->getSettingValue<int64_t>("max-mb"))) {
            log::info("{} would need {:.0f} MB, leaving it as a stream", key, mb);
            return nullptr;
        }

        FMOD_MODE sampleMode = (mode & ~(FMOD_CREATESTREAM | FMOD_CREATECOMPRESSEDSAMPLE | FMOD_NONBLOCKING | FMOD_OPENONLY | FMOD_OPENMEMORY_POINT))
            | FMOD_CREATESAMPLE;
        if (mode & IN_MEMORY) sampleMode |= FMOD_OPENMEMORY;
        FMOD::Sound* sound = nullptr;
        result = system->createSound(name, sampleMode, exinfo, &sound);
        if (result != FMOD_OK || !sound) {
            log::warn("Could not decode {} (FMOD error {})", key, static_cast<int>(result));
            return nullptr;
        }
        while (g_cache.size() >= MAX_SONGS) {
            g_cache.front().sound->release();
            g_cache.erase(g_cache.begin());
        }
        g_cache.push_back({ key, sound });
        log::info("Decoded {} once: about {:.0f} MB in {:.0f} ms", key, mb, msSince(start));
        return sound;
    }

    // Plain files and whole in-memory songs only; anything fancier is left alone.
    bool isPlainSong(char const* name, FMOD_MODE mode, FMOD_CREATESOUNDEXINFO* exinfo) {
        if (!name || (mode & (FMOD_OPENUSER | FMOD_OPENRAW | FMOD_OPENONLY))) return false;
        if (!exinfo) return !(mode & IN_MEMORY);
        return !exinfo->fileoffset && !exinfo->numsubsounds && !exinfo->inclusionlist
            && !exinfo->pcmreadcallback && !exinfo->pcmsetposcallback && !exinfo->nonblockcallback
            && !exinfo->fileuseropen && !exinfo->fileuserread && !exinfo->fileuserasyncread;
    }

    FMOD::Sound* trySwap(FMOD::System* system, char const* name, FMOD_MODE mode, FMOD_CREATESOUNDEXINFO* exinfo, char const* via) {
        if (t_bypass) return nullptr;
        bool plain = isPlainSong(name, mode, exinfo);
        bool enabled = Mod::get()->getSettingValue<bool>("enabled");
        FMOD::Sound* sound = (plain && enabled && g_songScope > 0) ? decodedSong(system, name, mode, exinfo) : nullptr;
        log::info("{}: {} mode {:#x}, exinfo {}, plain {}, level {} -> {}", via,
            (mode & (IN_MEMORY | FMOD_OPENUSER)) || !name ? "(memory)" : name, static_cast<unsigned>(mode),
            exinfo != nullptr, plain, g_songScope > 0, sound ? "decoded copy" : "stream");
        return sound;
    }

    // ---- timing ----------------------------------------------------------
    struct Timing {
        bool active = false;
        int restarts = 0;
        Clock::time_point begin, lastFrame;
        double slowest = 0, reset = 0, open = 0, prepare = 0, start = 0, seek = 0;
        double sumSlowest = 0; int samples = 0;
    } g_time;

    struct Adds {
        double& total; Clock::time_point t = Clock::now();
        explicit Adds(double& d) : total(d) {}
        ~Adds() { total += msSince(t); }
    };

    struct LastLoad {
        bool valid = false;
        std::string path;
        float speed = 1, unknown = 0, volume = 1;
        bool loop = false;
        int musicID = 0, channelID = 0;
        bool dontReset = false;
    } g_lastLoad;
    bool g_seekLogged = false;

    // ---- FMOD hooks ------------------------------------------------------
    // Inside a detour, calling the hooked function runs the original.
    FMOD_RESULT createStreamHook(FMOD::System* self, char const* name, FMOD_MODE mode, FMOD_CREATESOUNDEXINFO* exinfo, FMOD::Sound** out) {
        Adds timer(g_time.open);
        if (out) {
            if (auto sound = trySwap(self, name, mode, exinfo, "createStream")) { *out = sound; return FMOD_OK; }
        }
        Bypass bypass;
        return self->createStream(name, mode, exinfo, out);
    }
    FMOD_RESULT createSoundHook(FMOD::System* self, char const* name, FMOD_MODE mode, FMOD_CREATESOUNDEXINFO* exinfo, FMOD::Sound** out) {
        if (out && (mode & FMOD_CREATESTREAM)) {
            if (auto sound = trySwap(self, name, mode, exinfo, "createSound")) { *out = sound; return FMOD_OK; }
        }
        Bypass bypass;
        return self->createSound(name, mode, exinfo, out);
    }
    FMOD_RESULT releaseHook(FMOD::Sound* self) {
        if (!t_bypass) {
            std::lock_guard lock(g_lock);
            for (auto& e : g_cache) {
                if (e.sound == self) { stopChannelsPlaying(self); return FMOD_OK; }
            }
        }
        return self->release();
    }

    template <class F>
    bool hookExport(HMODULE fmod, char const* symbol, F detour, char const* label) {
        auto address = reinterpret_cast<void*>(GetProcAddress(fmod, symbol));
        if (!address) { log::error("{} was not found in fmod.dll", label); return false; }
        auto result = Mod::get()->hook(address, detour, label);
        if (!result) { log::error("Could not hook {}: {}", label, result.unwrapErr()); return false; }
        return true;
    }
}

$on_mod(Loaded) {
    auto fmod = GetModuleHandleA("fmod.dll");
    if (!fmod) { log::error("fmod.dll is not loaded"); return; }
    // Hook release first: without it the game could free a song we still hold.
    if (!hookExport(fmod, "?release@Sound@FMOD@@QEAA?AW4FMOD_RESULT@@XZ", &releaseHook, "FMOD::Sound::release")) return;
    hookExport(fmod, "?createStream@System@FMOD@@QEAA?AW4FMOD_RESULT@@PEBDIPEAUFMOD_CREATESOUNDEXINFO@@PEAPEAVSound@2@@Z", &createStreamHook, "FMOD::System::createStream");
    hookExport(fmod, "?createSound@System@FMOD@@QEAA?AW4FMOD_RESULT@@PEBDIPEAUFMOD_CREATESOUNDEXINFO@@PEAPEAVSound@2@@Z", &createSoundHook, "FMOD::System::createSound");
}

class $modify(SmoothFMOD, FMODAudioEngine) {
    void loadMusic(std::string path, float speed, float unknown, float volume, bool shouldLoop, int musicID, int channelID, bool dontReset) {
        g_lastLoad = { true, path, speed, unknown, volume, shouldLoop, musicID, channelID, dontReset };
        FMODAudioEngine::loadMusic(path, speed, unknown, volume, shouldLoop, musicID, channelID, dontReset);
    }
    void setMusicTimeMS(unsigned int time, bool dontWait, int musicID) {
        double before = g_time.seek;
        {
            Adds timer(g_time.seek);
            FMODAudioEngine::setMusicTimeMS(time, dontWait, musicID);
        }
        if (g_songScope > 0 && !g_seekLogged) {
            g_seekLogged = true;
            auto it = m_fmodMusic.find(musicID);
            bool found = it != m_fmodMusic.end();
            log::info("First seek: to {} ms, dontWait {}, music {}, {} songs loaded, file {}, decoded copy {}, took {:.1f} ms",
                time, dontWait, musicID, m_fmodMusic.size(), found ? it->second.m_filePath : "(none)",
                found && isOurs(it->second.m_sound), g_time.seek - before);
        }
    }
};

class $modify(SmoothPlayLayer, PlayLayer) {
    struct Fields { int resets = 0; bool checkedSong = false; };

    // If the song was opened before the level started, it is still a stream.
    // Repeat the game's own load call once so it goes through the swap.
    void takeOverSong() {
        if (m_fields->checkedSong || !Mod::get()->getSettingValue<bool>("enabled")) return;
        auto engine = FMODAudioEngine::sharedEngine();
        if (!g_lastLoad.valid) return;
        auto it = engine->m_fmodMusic.find(g_lastLoad.musicID);
        if (it == engine->m_fmodMusic.end() || !it->second.m_sound) return;
        m_fields->checkedSong = true;
        if (isOurs(it->second.m_sound)) return;
        auto load = g_lastLoad;
        log::info("Song {} was already open as a stream, reloading it", load.path);
        engine->stopAllMusic(true);
        engine->loadMusic(load.path, load.speed, load.unknown, load.volume, load.loop, load.musicID, load.channelID, load.dontReset);
    }

    bool init(GJGameLevel* level, bool dontCreateObjects) {
        SongScope scope;
        g_time = {};
        g_seekLogged = false;
        return PlayLayer::init(level, dontCreateObjects);
    }
    void prepareMusic(bool dontWait) {
        SongScope scope;
        Adds timer(g_time.prepare);
        takeOverSong();
        PlayLayer::prepareMusic(dontWait);
    }
    void startMusic() {
        SongScope scope;
        Adds timer(g_time.start);
        PlayLayer::startMusic();
    }
    void resetLevel() {
        SongScope scope;
        auto now = Clock::now();
        bool measure = m_fields->resets++ > 0; // the first one is the level loading
        g_time.active = measure;
        g_time.begin = now;
        g_time.lastFrame = now;
        g_time.slowest = g_time.reset = g_time.open = g_time.prepare = g_time.start = g_time.seek = 0;
        {
            Adds timer(g_time.reset);
            PlayLayer::resetLevel();
        }
    }
    void postUpdate(float dt) {
        PlayLayer::postUpdate(dt);
        if (!g_time.active) return;
        g_time.slowest = std::max(g_time.slowest, msSince(g_time.lastFrame));
        g_time.lastFrame = Clock::now();
        if (msSince(g_time.begin) < 500) return;

        g_time.active = false;
        if (g_time.slowest > 5000) return; // paused or tabbed out, not a freeze
        g_time.restarts++;
        g_time.samples++;
        g_time.sumSlowest += g_time.slowest;
        bool on = Mod::get()->getSettingValue<bool>("enabled");
        log::info("Restart {} ({}, {}): freeze {:.1f} ms | reset {:.1f}, prepareMusic {:.1f}, startMusic {:.1f}, open {:.1f}, seek {:.1f}",
            g_time.restarts, on ? "on" : "off", m_isPracticeMode ? "practice" : "normal",
            g_time.slowest, g_time.reset, g_time.prepare, g_time.start, g_time.open, g_time.seek);
        if (g_time.samples == 5) {
            if (Mod::get()->getSettingValue<bool>("show-timing")) {
                auto text = fmt::format("Restart freeze: {:.0f} ms average", g_time.sumSlowest / g_time.samples);
                Notification::create(text, NotificationIcon::Info, 1.5f)->show();
            }
            g_time.samples = 0;
            g_time.sumSlowest = 0;
        }
    }
    void onQuit() {
        PlayLayer::onQuit();
        g_time.active = false;
    }
};
