#include <Geode/Geode.hpp>
#include <Geode/ui/Popup.hpp>
#include <Geode/ui/ScrollLayer.hpp>
#include <Geode/ui/TextInput.hpp>
#include <Geode/binding/CCMenuItemSpriteExtra.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/PlayerObject.hpp>
#include <Geode/modify/PauseLayer.hpp>
#include <Geode/modify/CCKeyboardDispatcher.hpp>

#include <vector>
#include <string>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <cstring>
#include <random>
#include <algorithm>
#include <cmath>
#include <chrono>
#include <cctype>

using namespace geode::prelude;

// The grind decides where a "human" attempt should die; the replay core asks it
// each step whether to stop feeding inputs. Defined further down.
namespace grind {
    // how an attempt fails - a real player dies lots of ways, not just one
    enum DeathMode { Release, Hold, Miss, Late, Spam, Freeze, DeathModeCount };

    bool  shouldStop(int step);
    void  onLevelStart();
    void  onAttemptReset();
    void  setSpawn(int step); // StartPos: macro step we spawn at; deaths land >= it
    bool  active();      // a grind is running
    bool  causedDeath(); // we stopped the run this attempt
    int   deathMode();   // how this attempt dies
    int   deathStep();   // the step we start dying on
    int   lateAmt();     // steps to mistime a "late" input by
    float retryDelay();  // human pause before the next attempt, in seconds
}

// Opens the Mirage menu (defined after the menu class).
void openMirageMenu();

// ===========================================================================
//  Mirage - a small input recorder/replayer.
//
//  The macro is just a list of button events tagged with the gameplay step they
//  happened on. We record every handleButton the player makes, and on playback
//  we replay them when the level reaches the same step. Steps come from the
//  level timer (m_levelTime) times a fixed rate, so a recording made and played
//  on the same physics rate lines up.
// ===========================================================================
namespace mirage {

    enum class Mode { Idle, Recording, Playing };

    struct Event {
        int  step;     // gameplay step the input happened on
        int  button;   // 1 = jump, 2 = left, 3 = right
        bool down;     // press or release
        bool p1;       // which player (handleButton's isPlayer1 flag)
    };

    // A snapshot of the players' positions on a step. Recording these and forcing
    // them back on replay keeps the run on its exact path, so it can't drift and
    // die in a different spot each attempt (GD physics isn't bit-identical).
    struct Fix {
        int   step;
        float x1, y1, r1;
        float x2, y2, r2;
    };

    static Mode               g_mode = Mode::Idle;
    static std::vector<Event> g_tape;
    static std::vector<Fix>   g_fixes;
    static size_t             g_head    = 0;     // next event to replay
    static size_t             g_fixHead = 0;     // next position fix to apply
    static bool               g_feeding = false; // true while we inject our own input
    static bool               g_deathPerturbed = false; // a one-shot miss/late already applied
    static int                g_offset = 0;      // macro step - game step (StartPos)
    static bool               g_synced = false;  // offset found for this attempt

    // Steps-per-second the macro counts at (a setting; 240 matches classic play).
    static float rate() {
        return static_cast<float>(Mod::get()->getSettingValue<int64_t>("tps"));
    }

    static int stepOf(GJBaseGameLayer* gl) {
        return static_cast<int>(gl->m_gameState.m_levelTime * rate());
    }

    static int lastStep() {
        return g_tape.empty() ? 0 : g_tape.back().step;
    }

    // Split a "a,b,c;" row list, handing each row's comma fields to `fn`.
    static void forEachRow(std::string const& s, std::function<void(std::vector<std::string> const&)> fn) {
        size_t i = 0;
        while (i < s.size()) {
            size_t end = s.find(';', i);
            if (end == std::string::npos) break;
            std::string row = s.substr(i, end - i);
            i = end + 1;
            std::vector<std::string> cols;
            size_t p = 0;
            while (true) {
                size_t c = row.find(',', p);
                cols.push_back(row.substr(p, c == std::string::npos ? std::string::npos : c - p));
                if (c == std::string::npos) break;
                p = c + 1;
            }
            fn(cols);
        }
    }

    // --- saving: line 1 = inputs, line 2 = position fixes ----------------------
    static std::string serialize() {
        std::string out;
        out.reserve(g_tape.size() * 12 + g_fixes.size() * 32);
        for (auto const& e : g_tape)
            out += fmt::format("{},{},{},{};", e.step, e.button, e.down ? 1 : 0, e.p1 ? 1 : 0);
        out += '\n';
        for (auto const& f : g_fixes)
            out += fmt::format("{},{:.3f},{:.3f},{:.2f},{:.3f},{:.3f},{:.2f};",
                f.step, f.x1, f.y1, f.r1, f.x2, f.y2, f.r2);
        return out;
    }

    static void deserialize(std::string const& in) {
        g_tape.clear();
        g_fixes.clear();
        size_t nl = in.find('\n');
        std::string tapePart = (nl == std::string::npos) ? in : in.substr(0, nl);
        std::string fixPart  = (nl == std::string::npos) ? "" : in.substr(nl + 1);

        auto toInt   = [](std::string const& s, int d = 0) { try { return std::stoi(s); } catch (...) { return d; } };
        auto toFloat = [](std::string const& s) { try { return std::stof(s); } catch (...) { return 0.f; } };

        forEachRow(tapePart, [&](std::vector<std::string> const& c) {
            if (c.size() < 4) return;
            g_tape.push_back({ toInt(c[0]), toInt(c[1]), toInt(c[2]) != 0, toInt(c[3]) != 0 });
        });
        forEachRow(fixPart, [&](std::vector<std::string> const& c) {
            if (c.size() < 7) return;
            g_fixes.push_back({ toInt(c[0]), toFloat(c[1]), toFloat(c[2]), toFloat(c[3]),
                                toFloat(c[4]), toFloat(c[5]), toFloat(c[6]) });
        });
    }

    // --- a folder of named macros ---------------------------------------------
    static std::filesystem::path macrosDir() {
        auto d = Mod::get()->getSaveDir() / "macros";
        std::error_code ec;
        std::filesystem::create_directories(d, ec);
        return d;
    }

    static bool importGDR2(std::filesystem::path const& path); // defined below

    // Full filenames (with extension) of every loadable macro: Mirage's own .txt
    // and dropped-in .gdr2 files.
    static std::vector<std::string> listMacros() {
        std::vector<std::string> names;
        std::error_code ec;
        for (auto const& entry : std::filesystem::directory_iterator(macrosDir(), ec)) {
            if (!entry.is_regular_file()) continue;
            auto ext = entry.path().extension().string();
            if (ext == ".txt" || ext == ".gdr2")
                names.push_back(entry.path().filename().string());
        }
        std::sort(names.begin(), names.end());
        return names;
    }

    // Load any supported macro file by full name (.gdr2 or .txt).
    static bool loadFile(std::string const& fileName) {
        auto path = macrosDir() / fileName;
        if (fileName.size() >= 5 && fileName.substr(fileName.size() - 5) == ".gdr2")
            return importGDR2(path);
        auto res = utils::file::readString(path);
        if (!res) return false;
        deserialize(res.unwrap());
        return true;
    }

    static void saveAs(std::string const& name) {
        if (name.empty()) return;
        (void)utils::file::writeString(macrosDir() / (name + ".txt"), serialize());
    }

    // Read a .gdr2 (the standard community macro format) into Mirage's tape. We
    // parse the documented binary layout directly: "GDR" magic, a varint/string/
    // float header, an extension block (we read the position track if present),
    // a death list, then packed per-player inputs.
    static bool importGDR2(std::filesystem::path const& path) {
        auto res = utils::file::readBinary(path);
        if (!res) return false;
        std::vector<uint8_t> d = res.unwrap();
        size_t pos = 0;
        auto need = [&](size_t n) { return pos + n <= d.size(); };
        auto varu = [&](uint64_t& v) -> bool {
            v = 0; int sh = 0;
            while (sh <= 63) { if (pos >= d.size()) return false; uint8_t b = d[pos++]; v |= uint64_t(b & 0x7f) << sh; if (!(b & 0x80)) return true; sh += 7; }
            return false;
        };
        auto vsz = [&](size_t& v) -> bool { uint64_t r; if (!varu(r)) return false; v = (size_t)r; return true; };
        auto str = [&](std::string& s) -> bool { size_t n; if (!vsz(n)) return false; if (n > 0xffff || !need(n)) return false; s.assign((char const*)&d[pos], n); pos += n; return true; };
        auto f32 = [&](float& f) -> bool { if (!need(4)) return false; uint8_t r[4] = { d[pos + 3], d[pos + 2], d[pos + 1], d[pos] }; pos += 4; std::memcpy(&f, r, 4); return true; };
        auto f64 = [&](double& f) -> bool { if (!need(8)) return false; uint8_t r[8]; for (int i = 0; i < 8; i++) r[i] = d[pos + 7 - i]; pos += 8; std::memcpy(&f, r, 8); return true; };

        if (!need(3) || d[0] != 'G' || d[1] != 'D' || d[2] != 'R') return false;
        pos = 3;
        uint64_t version; if (!varu(version) || version < 2) return false;
        std::string inputTag, author, desc, botName, levelName; float duration; double framerate;
        uint64_t gameVersion, seed, coins, ldm, platf, botVer, levelId;
        if (!str(inputTag) || !str(author) || !str(desc) || !f32(duration) || !varu(gameVersion)
            || !f64(framerate) || !varu(seed) || !varu(coins) || !varu(ldm) || !varu(platf)
            || !str(botName) || !varu(botVer) || !varu(levelId) || !str(levelName)) return false;
        bool platformer = platf != 0;

        size_t extSize; if (!vsz(extSize) || !need(extSize)) return false;
        std::vector<Fix> fixes;
        if (extSize >= 4 && d[pos] == 'X' && d[pos + 1] == 'D' && d[pos + 2] == 'P') {
            bool xdp2 = d[pos + 3] == '2';
            size_t epos = pos + 4;
            auto evaru = [&](uint64_t& v) -> bool { v = 0; int sh = 0; while (sh <= 63) { if (epos >= pos + extSize) return false; uint8_t b = d[epos++]; v |= uint64_t(b & 0x7f) << sh; if (!(b & 0x80)) return true; sh += 7; } return false; };
            auto ef32 = [&](float& f) -> bool { if (epos + 4 > pos + extSize) return false; uint8_t r[4] = { d[epos + 3], d[epos + 2], d[epos + 1], d[epos] }; epos += 4; std::memcpy(&f, r, 4); return true; };
            uint64_t pc; if (evaru(pc)) {
                uint64_t prev = 0;
                for (uint64_t i = 0; i < pc; i++) {
                    uint64_t delta; Fix fx{};
                    if (!evaru(delta) || !ef32(fx.x1) || !ef32(fx.y1) || !ef32(fx.x2) || !ef32(fx.y2)) break;
                    if (xdp2 && (!ef32(fx.r1) || !ef32(fx.r2))) break;
                    prev += delta; fx.step = (int)prev; fixes.push_back(fx);
                }
            }
        }
        pos += extSize;

        size_t deathCount; if (!vsz(deathCount)) return false;
        for (size_t i = 0; i < deathCount; i++) { uint64_t dd; if (!varu(dd)) return false; }

        size_t inputCount, p1Count; if (!vsz(inputCount) || !vsz(p1Count)) return false;
        bool hasInputExt = !inputTag.empty();
        std::vector<Event> tape;
        uint64_t prevFrame[2] = { 0, 0 };
        for (size_t i = 0; i < inputCount; i++) {
            bool p2 = i >= p1Count; int pi = p2 ? 1 : 0;
            uint64_t packed; if (!varu(packed)) return false;
            Event e{}; e.p1 = !p2;
            if (platformer) { uint64_t delta = packed >> 3; uint8_t btn = (uint8_t)((packed >> 1) & 3); e.button = btn ? btn : 1; e.down = (packed & 1) != 0; e.step = (int)(prevFrame[pi] + delta); }
            else { uint64_t delta = packed >> 1; e.button = 1; e.down = (packed & 1) != 0; e.step = (int)(prevFrame[pi] + delta); }
            prevFrame[pi] = e.step;
            if (hasInputExt) { size_t ies; if (!vsz(ies) || !need(ies)) return false; pos += ies; }
            tape.push_back(e);
        }
        std::sort(tape.begin(), tape.end(), [](Event const& a, Event const& b) { return a.step < b.step; });
        std::sort(fixes.begin(), fixes.end(), [](Fix const& a, Fix const& b) { return a.step < b.step; });
        g_tape = std::move(tape);
        g_fixes = std::move(fixes);
        g_head = 0; g_fixHead = 0;
        return !g_tape.empty();
    }

    static void startRecording() {
        g_tape.clear();
        g_fixes.clear();
        g_head = 0;
        g_fixHead = 0;
        g_mode = Mode::Recording;
    }

    static void startPlaying() {
        if (g_tape.empty()) return;
        g_head = 0;
        g_fixHead = 0;
        g_offset = 0;
        g_synced = false;
        g_mode = Mode::Playing;
    }

    static void stop() {
        g_mode = Mode::Idle;
    }

    // Record one position snapshot per step while recording.
    static void recordFix(PlayLayer* pl, int step) {
        if (!pl->m_player1) return;
        if (!g_fixes.empty() && g_fixes.back().step >= step) return; // one per step
        Fix f{};
        f.step = step;
        auto p1 = pl->m_player1->getPosition();
        f.x1 = p1.x; f.y1 = p1.y; f.r1 = pl->m_player1->getRotation();
        if (pl->m_player2) {
            auto p2 = pl->m_player2->getPosition();
            f.x2 = p2.x; f.y2 = p2.y; f.r2 = pl->m_player2->getRotation();
        }
        g_fixes.push_back(f);
    }

    // StartPos sync: on the first frame, match where the player spawns to the
    // recorded path so ONE macro can play from the level start OR any StartPos.
    // Needs the position track (record with Mirage, or a GDR2 that has positions).
    static void syncStartPos(PlayLayer* pl, int curStep) {
        if (!pl || !pl->m_player1) return;
        if (!pl->m_startPosObject && curStep <= 2) return; // startpos object can be null a frame
        g_synced = true; g_offset = 0;
        if (!pl->m_startPosObject) { grind::setSpawn(0); return; } // level start - play from 0
        if (g_fixes.empty()) { grind::setSpawn(0); return; }       // nothing to match against
        auto sp = pl->m_startPosObject->getPosition();
        float best = -1.f; int O = 0;
        for (auto const& f : g_fixes) {
            float dx = f.x1 - sp.x, dy = f.y1 - sp.y, dd = dx * dx + dy * dy;
            if (best < 0.f || dd < best) { best = dd; O = f.step; }
        }
        g_offset = O - curStep; if (g_offset < 0) g_offset = 0;
        while (g_head < g_tape.size() && g_tape[g_head].step < O) g_head++;
        while (g_fixHead < g_fixes.size() && g_fixes[g_fixHead].step < O) g_fixHead++;
        grind::setSpawn(O);
    }

    // Force the players back onto the recorded path on replay, so the run is
    // identical every attempt. Skipped once the grind decides to die, so the
    // player can actually fall and fail there.
    static void restoreFix(PlayLayer* pl, int step) {
        int ms = step + g_offset;
        if (!pl->m_player1 || grind::shouldStop(ms)) return;
        while (g_fixHead < g_fixes.size() && g_fixes[g_fixHead].step < ms) g_fixHead++;
        if (g_fixHead >= g_fixes.size() || g_fixes[g_fixHead].step != ms) return;
        Fix const& f = g_fixes[g_fixHead];
        pl->m_player1->setPosition({ f.x1, f.y1 });
        pl->m_player1->setRotation(f.r1);
        if (pl->m_player2) {
            pl->m_player2->setPosition({ f.x2, f.y2 });
            pl->m_player2->setRotation(f.r2);
        }
    }

    // Carry out the chosen death once we pass the death step. Position is no
    // longer forced here (see restoreFix), so a wrong/missing/late input makes the
    // player actually fail - and it looks different per mode.
    static void executeDeath(GJBaseGameLayer* gl, int step) {
        auto pl = PlayLayer::get();
        auto releaseAll = [&] {
            if (!pl) return;
            if (pl->m_player1) pl->m_player1->releaseAllButtons();
            if (pl->m_player2) pl->m_player2->releaseAllButtons();
        };
        int mode = grind::deathMode();
        if (step > grind::deathStep() + 90) { releaseAll(); return; } // guarantee a death

        switch (mode) {
            case grind::Release:
            case grind::Freeze:
                releaseAll();
                return;
            case grind::Hold:
                return; // keep whatever was held (overshoot / no jump)
            case grind::Miss:
            case grind::Late: {
                while (g_head < g_tape.size() && g_tape[g_head].step <= step) {
                    Event const& e = g_tape[g_head];
                    bool skip = false;
                    if (e.down && !g_deathPerturbed) {
                        if (mode == grind::Miss) { skip = true; g_deathPerturbed = true; }
                        else { // Late: hold this press back a few steps
                            if (step < e.step + grind::lateAmt()) break;
                            g_deathPerturbed = true;
                        }
                    }
                    g_head++;
                    if (!skip) { g_feeding = true; gl->handleButton(e.down, e.button, e.p1); g_feeding = false; }
                }
                return;
            }
            case grind::Spam: {
                while (g_head < g_tape.size() && g_tape[g_head].step <= step) {
                    Event const& e = g_tape[g_head++];
                    g_feeding = true; gl->handleButton(e.down, e.button, e.p1); g_feeding = false;
                }
                if ((step % 7) == 0) { // panic mash
                    g_feeding = true;
                    gl->handleButton(true, 1, true);
                    gl->handleButton(false, 1, true);
                    g_feeding = false;
                }
                return;
            }
        }
    }

    // Replay every event due this step. Called once per gameplay frame.
    static void feed(GJBaseGameLayer* gl) {
        if (g_mode != Mode::Playing || !PlayLayer::get()) return;
        int step = stepOf(gl);
        if (!g_synced) syncStartPos(PlayLayer::get(), step);
        int ms = step + g_offset; // macro step (= step when not on a startpos)

        // Human Grind: once we hit the death step, hand off to the death routine.
        if (grind::shouldStop(ms)) {
            executeDeath(gl, ms);
            return;
        }

        while (g_head < g_tape.size() && g_tape[g_head].step <= ms) {
            Event const& e = g_tape[g_head++];
            g_feeding = true;
            gl->handleButton(e.down, e.button, e.p1);
            g_feeding = false;
        }
        if (g_head >= g_tape.size() && ms > lastStep() + 30)
            g_mode = Mode::Idle; // ran off the end of the tape
    }
}

// ===========================================================================
//  Human Grind
//
//  Turns a clean replay into something that plays out like a real grind: it
//  learns the level over many attempts, walls on the hard parts, gets nervous
//  near a new best, tilts when it's stuck on one part, and remembers how far it
//  got between sessions (with a bit of rust after a break). Each attempt it
//  picks a step to die on; the replay core stops feeding inputs there.
// ===========================================================================
namespace grind {
    static std::mt19937 rng{ std::random_device{}() };
    static float uni() { return std::uniform_real_distribution<float>(0.f, 1.f)(rng); }

    static bool  g_on        = false; // a grind is running for this macro
    static bool  g_died      = false; // we stopped the run this attempt
    static int   g_deathMode = Release; // how this attempt dies
    static int   g_lateAmt   = 5;     // steps to mistime a Late death by
    static int   g_death     = -1;    // step to die on (-1 = clean completion)
    static int   g_startStep = 0;     // macro step the player spawns at (StartPos)
    static int   g_len     = 1;       // macro length in steps
    static int   g_session = 0;       // attempts this sitting (the safety cap)
    static int   g_total   = 0;       // lifetime attempts (persisted)
    static int   g_best    = -1;      // furthest step reached
    static int   g_hold    = 0;       // hold-back attempts left after a new best
    static int   g_tilt    = 0;       // frustrated attempts left
    static int   g_stuckSec = -1, g_stuckN = 0;
    static float g_mood    = 1.f;
    static int   g_cap     = 60000;

    static std::vector<int>   secStart, secEnd, req, reached, killSpot;
    static std::vector<float> hardness;
    static std::string g_key;

    static bool enabled() { return Mod::get()->getSettingValue<bool>("grind"); }
    static bool extras()  { return Mod::get()->getSettingValue<bool>("grind-extras"); }
    static int  targetN() {
        return std::clamp(static_cast<int>(Mod::get()->getSettingValue<int64_t>("grind-attempts")), 20, 80000);
    }

    static long long nowMs() {
        using namespace std::chrono;
        return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
    }

    // Chance of clearing a section given how much it's been practised. ~0 when
    // new (you can't fluke a part you haven't learned), 50% near 0.6*req, capping
    // below 1 for hard parts so even a learned wall still chokes sometimes.
    static float passProb(int i) {
        if (req[i] <= 1) return 0.997f;
        float h = i < (int)hardness.size() ? hardness[i] : 0.f;
        float cap = std::clamp(0.985f - h * 0.40f, 0.45f, 0.985f);
        float x = (float)reached[i] / (float)std::max(1, req[i]);
        return cap / (1.f + std::exp(-8.f * (x - 0.6f)));
    }

    // First section at/after the spawn point - you can't die before where you start.
    static int firstSection() {
        int S = (int)secEnd.size(), s = 0;
        while (s < S && secEnd[s] <= g_startStep) s++;
        return std::min(s, std::max(0, S - 1));
    }

    // Where in a section you die - the same stable spot each time (a real wall
    // kills you at the same spike), with a little jitter. Never before the spawn.
    static int dieAt(int i) {
        int a = secStart[i], b = std::max(a + 1, secEnd[i]);
        int spot = i < (int)killSpot.size() ? killSpot[i] : (a + (b - a) / 2);
        int jit = std::max(1, (b - a) / 16);
        int lo = std::max(a, g_startStep);
        if (lo > b - 1) lo = b - 1;
        return std::clamp(spot + (int)(uni() * (2 * jit + 1)) - jit, lo, b - 1);
    }

    static int cuspSection() {
        if (g_best <= 0) return -1;
        for (int i = 0; i < (int)secEnd.size(); ++i)
            if (secEnd[i] > g_best) return i;
        return -1;
    }

    static float attemptMood() {
        float m = g_mood;
        if (extras()) {
            float warm = std::clamp(g_session / 12.f, 0.f, 1.f);
            m *= 1.f - (1.f - warm) * 0.12f;                                  // cold start
            if (g_session > 120) m *= 1.f - std::min(0.12f, (g_session - 120) * 0.0006f); // fatigue
            if (g_tilt > 0) m *= 0.88f;                                       // tilt
        }
        return m;
    }

    static void updateStuck(int death) {
        if (death < 0) { g_stuckN = 0; return; }
        int s = 0;
        for (int i = (int)secStart.size() - 1; i >= 0; --i) if (death >= secStart[i]) { s = i; break; }
        if (s == g_stuckSec) g_stuckN++;
        else { g_stuckSec = s; g_stuckN = 1; }
        if (extras() && g_stuckN >= 18 && g_tilt == 0 && uni() < 0.5f) {
            g_tilt = 3 + (int)(uni() * 4);
            g_stuckN = 0;
        }
    }

    // One attempt, section by section from the start. Returns the death step, or
    // -1 for a clean completion.
    static int simulateAttempt() {
        g_total++; g_session++;
        if (g_session > g_cap) return -1;

        if (uni() < 0.10f) g_mood += uni() * 0.44f - 0.22f;
        g_mood += uni() * 0.06f - 0.03f;
        g_mood = std::clamp(g_mood, 0.80f, 1.18f);

        int S = (int)secStart.size();
        bool ex = extras();
        int start = firstSection(); // where you spawn from (0 unless on a far StartPos)

        if (ex && S - start > 6 && uni() < 0.03f) { // forgetting
            int e = std::clamp(start + (int)(uni() * ((S - start) * 0.5f)), start, S - 1);
            if (reached[e] > req[e] + 1) reached[e] -= 1 + (int)(uni() * 2.f);
        }
        if (ex && S - start > 3 && g_session > 6 && uni() < 0.010f) // brain-fart
            return dieAt(std::clamp(start + (int)(uni() * ((S - start) * 0.6f)), start, S - 1));
        if (ex && g_session > 4 && uni() < 0.004f) { // lag spike
            int hi = std::max(g_startStep + 2, g_best > 0 ? g_best : g_len / 4);
            return std::clamp(g_startStep + 1 + (int)(uni() * (hi - g_startStep)), g_startStep + 1, g_len - 1);
        }

        float mood = attemptMood();
        int cusp = ex ? cuspSection() : -1;
        bool relief = false;
        for (int i = start; i < S; ++i) {
            reached[i]++;
            float base = passProb(i);
            float pp = (req[i] <= 1) ? base : std::clamp(base * mood, 0.f, 0.985f);
            if (ex && cusp >= 0 && (i == cusp || i == cusp - 1)) pp *= (i == cusp) ? 0.85f : 0.92f;
            if (ex && secStart[i] > 0.86f * (float)g_len) pp *= 0.90f; // last-part nerves
            if (ex && relief) pp *= 0.85f;                              // relief death after a wall
            relief = false;
            if (uni() > pp) return dieAt(i);
            if (ex && i < (int)hardness.size() && hardness[i] >= 0.9f) relief = true;
        }
        return -1;
    }

    static int hardGapsCrossed(int step) {
        int n = 0;
        for (size_t i = 0; i < hardness.size(); ++i)
            if (hardness[i] >= 0.9f && i < secEnd.size() && (int)secEnd[i] <= step) n++;
        return n;
    }
    static int consolidationCount(float pct, int hard) {
        float base = 4.f + pct * 9.f + hard * 4.f;
        return std::clamp((int)std::lround(base * (0.60f + uni() * 0.90f)), 2, 60);
    }
    static int earlierDeath() {
        int lo = g_startStep + 1;
        if (g_best <= g_startStep + 1)
            return std::max(lo, g_startStep + (int)((g_len - g_startStep) * 0.10f));
        return std::clamp(g_startStep + (int)((g_best - g_startStep) * (0.15f + uni() * 0.45f)),
            lo, std::max(lo, g_best - 1));
    }

    // The death step for the next attempt, with the new-best hold-back applied.
    static void rollDeathMode() {
        static const int w[DeathModeCount] = { 5, 3, 5, 4, 2, 2 }; // Release,Hold,Miss,Late,Spam,Freeze
        int total = 0; for (int x : w) total += x;
        int r = (int)(uni() * total), acc = 0; g_deathMode = Release;
        for (int i = 0; i < DeathModeCount; ++i) { acc += w[i]; if (r < acc) { g_deathMode = i; break; } }
        g_lateAmt = 3 + (int)(uni() * 8.f);
    }

    static int nextDeath() {
        if (g_tilt > 0) g_tilt--;
        rollDeathMode();
        int d = simulateAttempt();
        if (g_hold > 0) { g_hold--; return earlierDeath(); }
        if (d < 0) return -1;
        if (d > g_best) {
            g_best = d;
            g_hold = consolidationCount((float)d / (float)std::max(1, g_len), hardGapsCrossed(d));
        }
        updateStuck(d);
        return d;
    }

    // --- per-macro memory with rust over a real break -------------------------
    static std::string keyFor() {
        std::string name = "lvl";
        if (auto* pl = PlayLayer::get(); pl && pl->m_level)
            name = std::string(pl->m_level->m_levelName);
        std::string s;
        for (char c : name) if (std::isalnum((unsigned char)c)) s.push_back(c);
        if (s.size() > 24) s.resize(24);
        return "grind_" + s + "_" + std::to_string(g_len) + "_" + std::to_string(mirage::g_tape.size());
    }
    static float rust(double hours) {
        if (hours <= 0) return 1.f;
        return std::clamp(0.40f + 0.60f * (float)std::exp(-hours / 48.0), 0.40f, 1.f);
    }
    static void loadMemory() {
        if (!Mod::get()->getSettingValue<bool>("grind-memory")) return;
        auto* mod = Mod::get();
        g_key = keyFor();
        int S = (int)secStart.size();
        if ((int)mod->getSavedValue<int64_t>(g_key + ".S", -1) != S) return;
        std::string packed = mod->getSavedValue<std::string>(g_key + ".reached", "");
        if (packed.empty()) return;
        std::vector<int> rv; std::string cur;
        for (char c : packed) { if (c == ',') { if (!cur.empty()) { try { rv.push_back(std::stoi(cur)); } catch (...) {} } cur.clear(); } else cur.push_back(c); }
        if (!cur.empty()) { try { rv.push_back(std::stoi(cur)); } catch (...) {} }
        if ((int)rv.size() != S) return;
        double last = mod->getSavedValue<double>(g_key + ".t", 0.0);
        double hours = last > 0 ? (nowMs() - last) / 3'600'000.0 : 0.0;
        float r = rust(std::max(0.0, hours));
        for (int i = 0; i < S; ++i) reached[i] = std::clamp((int)std::lround(rv[i] * r), 0, req[i]);
        g_best  = (int)mod->getSavedValue<int64_t>(g_key + ".best", -1);
        g_total = (int)mod->getSavedValue<int64_t>(g_key + ".total", 0);
    }
    static void saveMemory() {
        if (!Mod::get()->getSettingValue<bool>("grind-memory") || g_key.empty()) return;
        auto* mod = Mod::get();
        int S = (int)reached.size();
        std::string packed;
        for (int i = 0; i < S; ++i) { if (i) packed += ','; packed += std::to_string(reached[i]); }
        mod->setSavedValue<int64_t>(g_key + ".S", S);
        mod->setSavedValue<std::string>(g_key + ".reached", packed);
        mod->setSavedValue<int64_t>(g_key + ".best", g_best);
        mod->setSavedValue<int64_t>(g_key + ".total", g_total);
        mod->setSavedValue<double>(g_key + ".t", (double)nowMs());
    }

    // Build the section model from the recorded macro.
    static void build() {
        g_on = false; g_died = false; g_death = -1; g_startStep = 0;
        g_session = 0; g_best = -1; g_hold = 0; g_tilt = 0; g_stuckSec = -1; g_stuckN = 0; g_mood = 1.f;
        secStart.clear(); secEnd.clear(); req.clear(); reached.clear(); hardness.clear(); killSpot.clear();

        if (!enabled() || mirage::g_tape.empty()) return;
        int last = mirage::g_tape.back().step;
        if (last < 60) return; // too short to grind
        g_len = last;

        int S = std::clamp(last / 90, 12, 80);
        int seg = std::max(1, last / S);
        secStart.resize(S); secEnd.resize(S); killSpot.assign(S, 0);
        std::vector<int> count(S, 0);
        for (int i = 0; i < S; ++i) {
            secStart[i] = i * seg;
            secEnd[i]   = (i == S - 1) ? last : (i + 1) * seg;
            killSpot[i] = secStart[i] + (int)((0.30f + uni() * 0.45f) * (secEnd[i] - secStart[i]));
        }
        for (auto const& e : mirage::g_tape)
            count[std::clamp(e.step / seg, 0, S - 1)]++;

        std::vector<float> diff(S, 0.f);
        // Manual hard parts (the reliable control): comma list of percentages.
        std::string hp = Mod::get()->getSettingValue<std::string>("grind-hard-parts");
        std::string cur;
        auto apply = [&](std::string const& t) {
            if (t.empty()) return;
            try {
                float pct = std::stof(t);
                int s = std::clamp((int)(pct / 100.f * S), 0, S - 1);
                diff[s] = 1.0f;
                if (s > 0)     diff[s - 1] = std::max(diff[s - 1], 0.55f);
                if (s < S - 1) diff[s + 1] = std::max(diff[s + 1], 0.55f);
            } catch (...) {}
        };
        for (char c : hp) { if (c == ',') { apply(cur); cur.clear(); } else if (c != ' ') cur.push_back(c); }
        apply(cur);

        hardness = diff;
        std::vector<float> w(S, 0.f); double wsum = 0.0;
        for (int i = 0; i < S; ++i) { w[i] = std::pow(diff[i], 3.f); wsum += w[i]; }

        int target = targetN();
        g_cap = std::clamp(target * 3, 1000, 200000);
        req.resize(S); reached.assign(S, 0);
        if (wsum < 1e-6) { for (int i = 0; i < S; ++i) req[i] = 1; }
        else { double budget = target * 0.8; for (int i = 0; i < S; ++i) req[i] = std::max(1, (int)std::lround(budget * (w[i] / wsum))); }

        loadMemory();
        g_on = true;
        g_death = nextDeath();
    }

    // ---- API used by the replay core -----------------------------------------
    void onLevelStart() {
        if (mirage::g_mode == mirage::Mode::Playing) build();
    }
    void onAttemptReset() {
        if (!g_on) return;
        if (g_died) {
            g_died = false;
            g_death = nextDeath();
            saveMemory();
        }
    }
    bool shouldStop(int step) {
        if (!g_on || g_death < 0 || step < g_death) return false;
        g_died = true;
        return true;
    }

    // Told by StartPos sync which macro step we spawn at. Re-roll a death that
    // landed before the spawn so we don't withhold inputs from frame one.
    void setSpawn(int step) {
        g_startStep = std::max(0, step);
        if (g_on && g_death >= 0 && g_death < g_startStep)
            g_death = nextDeath();
    }

    bool active()      { return g_on; }
    bool causedDeath() { return g_died; }
    int  deathMode()   { return g_deathMode; }
    int  deathStep()   { return g_death; }
    int  lateAmt()     { return g_lateAmt; }

    // Pause before the next attempt: a quick rage retry after a dumb early death,
    // a normal beat mid-level, a long calm-down after a deep run, the odd sigh,
    // and faster mashing while tilted.
    float retryDelay() {
        float pct = g_death > 0 ? (float)g_death / (float)std::max(1, g_len) : 0.f;
        float d;
        if (pct < 0.15f)      d = 0.22f + uni() * 0.33f;
        else if (pct < 0.55f) d = 0.45f + uni() * 0.75f;
        else                  d = 1.10f + pct * 2.4f + uni() * 1.4f;
        if (uni() < 0.08f)    d += 1.5f + uni() * 3.0f;
        if (g_tilt > 0)       d *= 0.6f;
        return std::clamp(d, 0.15f, 8.f);
    }
}

// ---------------------------------------------------------------------------
//  Input capture + replay
// ---------------------------------------------------------------------------
class $modify(MirageBaseLayer, GJBaseGameLayer) {
    void handleButton(bool down, int button, bool isPlayer1) {
        using namespace mirage;
        if (!g_feeding) {
            if (g_mode == Mode::Recording)
                g_tape.push_back({ stepOf(this), button, down, isPlayer1 });
            else if (g_mode == Mode::Playing)
                return; // ignore the player's own input while a macro is playing
        }
        GJBaseGameLayer::handleButton(down, button, isPlayer1);
    }

    // The gameplay step. We replay queued inputs here so they land on the same
    // step they were recorded on (this is the tick the engine processes input on,
    // not the visual frame).
    void processCommands(float dt, bool isHalfTick, bool isLastTick) {
        mirage::feed(this);
        GJBaseGameLayer::processCommands(dt, isHalfTick, isLastTick);
    }
};

class $modify(MiragePlayLayer, PlayLayer) {
    bool init(GJGameLevel* level, bool useReplay, bool dontCreateObjects) {
        if (!PlayLayer::init(level, useReplay, dontCreateObjects)) return false;
        grind::onLevelStart(); // build the grind model if we're playing a macro
        return true;
    }

    // After physics each step: record the path (recording) or force it back on
    // the recorded path (playback) so the run can't drift.
    void postUpdate(float dt) {
        PlayLayer::postUpdate(dt);
        using namespace mirage;
        int step = stepOf(this);
        if (g_mode == Mode::Recording) recordFix(this, step);
        else if (g_mode == Mode::Playing) restoreFix(this, step);

        // Instant respawn (skipped during a grind, which paces its own retries).
        if (Mod::get()->getSettingValue<bool>("instant-respawn") && !grind::active()
            && m_player1 && m_player1->m_isDead)
            this->resetLevel();
    }

    void destroyPlayer(PlayerObject* player, GameObject* obj) {
        if (Mod::get()->getSettingValue<bool>("noclip")) return; // phase through
        PlayLayer::destroyPlayer(player, obj);

        // Human retry pacing: after a grind death, wait a human-varied beat before
        // the next attempt instead of an instant or fixed retry. (Turn GD's
        // auto-retry off so this owns the timing.)
        if (grind::active() && grind::causedDeath()) {
            this->runAction(CCSequence::create(
                CCDelayTime::create(grind::retryDelay()),
                CCCallFunc::create(this, callfunc_selector(PlayLayer::delayedResetLevel)),
                nullptr));
        }
    }

    void resetLevel() {
        PlayLayer::resetLevel();
        using namespace mirage;
        g_head = 0;                       // replay from the top each attempt
        g_fixHead = 0;
        g_deathPerturbed = false;
        g_offset = 0; g_synced = false;   // re-sync StartPos each attempt

        if (g_mode == Mode::Recording) {
            int step = stepOf(this);
            // A restart from the very start (or a non-practice attempt) begins a
            // fresh recording. A practice checkpoint respawn instead keeps the run
            // up to that checkpoint and re-records from there, so the whole run
            // still lands in a single tape - you can record with practice on.
            if (!m_isPracticeMode || step <= 2) {
                g_tape.clear();
                g_fixes.clear();
            } else {
                while (!g_tape.empty() && g_tape.back().step >= step)
                    g_tape.pop_back();
                while (!g_fixes.empty() && g_fixes.back().step >= step)
                    g_fixes.pop_back();
            }
        }
        grind::onAttemptReset();          // roll the next attempt's death
    }

    void levelComplete() {
        PlayLayer::levelComplete();
        // Stop recording automatically when the run reaches the end.
        if (mirage::g_mode == mirage::Mode::Recording) mirage::stop();
    }
};

// ---------------------------------------------------------------------------
//  Gameplay tools
// ---------------------------------------------------------------------------
class $modify(MiragePlayerObject, PlayerObject) {
    void playDeathEffect() {
        if (Mod::get()->getSettingValue<bool>("no-death-effect")) return;
        PlayerObject::playDeathEffect();
    }
};

// ---------------------------------------------------------------------------
//  Keybinds (record / play / stop without pausing)
// ---------------------------------------------------------------------------
class $modify(MirageKeys, CCKeyboardDispatcher) {
    bool dispatchKeyboardMSG(cocos2d::enumKeyCodes key, bool down, bool repeat, double p3) {
        if (down && !repeat) {
            char c = 0;
            int k = static_cast<int>(key);
            if (k >= static_cast<int>(cocos2d::KEY_A) && k <= static_cast<int>(cocos2d::KEY_Z))
                c = static_cast<char>('A' + (k - static_cast<int>(cocos2d::KEY_A)));
            else if (k >= static_cast<int>(cocos2d::KEY_Zero) && k <= static_cast<int>(cocos2d::KEY_Nine))
                c = static_cast<char>('0' + (k - static_cast<int>(cocos2d::KEY_Zero)));

            if (c) {
                using namespace mirage;
                bool ctrl = this->getControlKeyPressed();
                auto hit = [&](const char* s) {
                    auto v = Mod::get()->getSettingValue<std::string>(s);
                    if (v.empty()) return false;
                    size_t plus = v.find('+');
                    bool needCtrl = plus != std::string::npos;     // "Ctrl+X"
                    if (needCtrl != ctrl) return false;            // modifier must match
                    char want = needCtrl ? (plus + 1 < v.size() ? v[plus + 1] : 0) : v[0];
                    return want && static_cast<char>(std::toupper((unsigned char)want)) == c;
                };
                // Open-menu key works anywhere; the macro keys only in a level.
                if (hit("key-menu")) {
                    openMirageMenu();
                }
                else if (PlayLayer::get()) {
                    if (hit("key-record"))    { (g_mode == Mode::Recording) ? stop() : startRecording(); }
                    else if (hit("key-play")) { (g_mode == Mode::Playing)   ? stop() : startPlaying();   }
                    else if (hit("key-stop")) { stop(); }
                }
            }
        }
        return CCKeyboardDispatcher::dispatchKeyboardMSG(key, down, repeat, p3);
    }
};

// ---------------------------------------------------------------------------
//  Menu
// ---------------------------------------------------------------------------
class MirageMenu : public geode::Popup {
protected:
    CCNode*           m_content    = nullptr; // swapped per page
    CCMenuItemSpriteExtra* m_back  = nullptr;
    CCLabelBMFont*    m_subtitle   = nullptr;
    // macros-page widgets (recreated each visit)
    CCLabelBMFont*    m_status     = nullptr;
    CCNode*           m_recordSpr  = nullptr;
    CCNode*           m_playSpr    = nullptr;
    ScrollLayer*      m_list       = nullptr;
    geode::TextInput* m_nameInput  = nullptr;
    // grind-page widget
    CCNode*           m_grindSpr   = nullptr;
    geode::TextInput* m_hardInput  = nullptr;

    bool init() {
        if (!Popup::init(420.f, 296.f)) return false;

        // Flat dark-violet panel with a thin magenta edge instead of the stock bg.
        m_bgSprite->setVisible(false);
        auto edge = CCScale9Sprite::create("square02b_001.png", { 0, 0, 80, 80 });
        edge->setContentSize(m_size + CCSize{ 7.f, 7.f });
        edge->setColor({ 190, 96, 234 });
        edge->setOpacity(95);
        edge->setZOrder(-3);
        m_mainLayer->addChildAtPosition(edge, Anchor::Center);

        auto bg = CCScale9Sprite::create("square02b_001.png", { 0, 0, 80, 80 });
        bg->setContentSize(m_size);
        bg->setColor({ 26, 17, 46 });
        bg->setZOrder(-2);
        m_mainLayer->addChildAtPosition(bg, Anchor::Center);

        // A slightly lighter inset card behind the page content, for depth.
        auto card = CCScale9Sprite::create("square02b_001.png", { 0, 0, 80, 80 });
        card->setContentSize({ m_size.width - 22.f, m_size.height - 84.f });
        card->setColor({ 18, 12, 34 });
        card->setOpacity(170);
        card->setZOrder(-2);
        m_mainLayer->addChildAtPosition(card, Anchor::Center, { 0.f, -18.f });

        auto line = CCLayerColor::create({ 190, 96, 234, 220 }, m_size.width - 40.f, 2.f);
        line->ignoreAnchorPointForPosition(false);
        line->setAnchorPoint({ 0.5f, 0.5f });
        line->setZOrder(-1);
        m_mainLayer->addChildAtPosition(line, Anchor::Top, { 0.f, -42.f });

        this->setTitle("Mirage", "goldFont.fnt", 0.9f, 18.f);
        m_subtitle = CCLabelBMFont::create("human macro", "bigFont.fnt");
        m_subtitle->setColor({ 200, 170, 235 });
        m_subtitle->setOpacity(160);
        m_subtitle->setScale(0.3f);
        m_mainLayer->addChildAtPosition(m_subtitle, Anchor::Top, { 0.f, -31.f });

        // back button (top-left), shown only on sub-pages
        auto backMenu = CCMenu::create();
        m_mainLayer->addChildAtPosition(backMenu, Anchor::TopLeft, { 24.f, -24.f });
        auto backSpr = CCSprite::createWithSpriteFrameName("GJ_arrow_03_001.png");
        backSpr->setScale(0.8f);
        m_back = CCMenuItemSpriteExtra::create(backSpr, this, menu_selector(MirageMenu::onBack));
        m_back->setPosition({ 0.f, 0.f });
        backMenu->addChild(m_back);

        m_content = CCNode::create();
        m_mainLayer->addChildAtPosition(m_content, Anchor::Center, { 0.f, -8.f });

        showHome();
        return true;
    }

    void clearContent() {
        m_content->removeAllChildren();
        m_status = nullptr; m_recordSpr = nullptr; m_playSpr = nullptr;
        m_list = nullptr; m_nameInput = nullptr; m_grindSpr = nullptr; m_hardInput = nullptr;
    }

    // Small scale-pop when a page appears.
    void animateIn() {
        m_content->stopAllActions();
        m_content->setScale(0.94f);
        m_content->runAction(CCEaseBackOut::create(CCScaleTo::create(0.18f, 1.f)));
    }

    // ---- Home --------------------------------------------------------------
    void showHome() {
        clearContent();
        m_back->setVisible(false);
        m_subtitle->setString("human macro engine");

        auto menu = CCMenu::create();
        menu->setPosition({ 0.f, 0.f });
        m_content->addChild(menu);

        auto nav = [&](const char* text, const char* icon, SEL_MenuHandler cb, float y) {
            const CCSize size{ 244.f, 42.f };
            auto box = roundPanel(12.f);
            box->setContentSize(size);
            box->setColor({ 58, 36, 108 });
            auto item = CCMenuItemSpriteExtra::create(box, this, cb);

            if (auto ic = CCSprite::createWithSpriteFrameName(icon)) {
                ic->setPosition({ 26.f, size.height / 2.f });
                float s = 22.f / std::max(ic->getContentSize().width, ic->getContentSize().height);
                ic->setScale(s);
                box->addChild(ic);
            }
            auto lbl = CCLabelBMFont::create(text, "goldFont.fnt");
            lbl->setScale(0.56f);
            lbl->setAnchorPoint({ 0.f, 0.5f });
            lbl->setPosition({ 48.f, size.height / 2.f });
            box->addChild(lbl);
            if (auto ch = CCSprite::createWithSpriteFrameName("GJ_arrow_03_001.png")) {
                ch->setFlipX(true);
                ch->setScale(0.5f);
                ch->setOpacity(150);
                ch->setPosition({ size.width - 22.f, size.height / 2.f });
                box->addChild(ch);
            }
            item->setPosition({ 0.f, y });
            menu->addChild(item);
        };
        nav("Macros",   "GJ_playBtn2_001.png",  menu_selector(MirageMenu::onNavMacros),    50.f);
        nav("Grind",    "GJ_starsIcon_001.png", menu_selector(MirageMenu::onNavGrind),      2.f);
        nav("Settings", "GJ_optionsBtn_001.png", menu_selector(MirageMenu::onNavSettings), -46.f);

        auto ver = CCLabelBMFont::create("v1.0.0  -  cat", "chatFont.fnt");
        ver->setScale(0.38f);
        ver->setOpacity(110);
        ver->setPosition({ 0.f, -104.f });
        m_content->addChild(ver);
        animateIn();
    }

    // ---- Macros ------------------------------------------------------------
    void showMacros() {
        clearContent();
        m_back->setVisible(true);
        m_subtitle->setString("macros");

        auto topMenu = CCMenu::create();
        topMenu->setPosition({ 0.f, 0.f });
        m_content->addChild(topMenu);

        auto makeToggle = [&](const char* label, bool record, float x) -> CCNode* {
            auto sw = makeSwitchNode();
            auto item = CCMenuItemSpriteExtra::create(sw, this,
                record ? menu_selector(MirageMenu::onRecordToggle) : menu_selector(MirageMenu::onPlayToggle));
            item->setPosition({ x, 92.f });
            topMenu->addChild(item);
            auto lbl = CCLabelBMFont::create(label, "bigFont.fnt");
            lbl->setScale(0.42f);
            lbl->setAnchorPoint({ 0.f, 0.5f });
            lbl->setPosition({ x + 18.f, 92.f });
            topMenu->addChild(lbl);
            return sw;
        };
        m_recordSpr = makeToggle("Record", true,  -96.f);
        m_playSpr   = makeToggle("Play",   false,  26.f);

        CCSize listSize{ 360.f, 104.f };
        auto listBg = CCScale9Sprite::create("square02b_001.png", { 0, 0, 80, 80 });
        listBg->setContentSize(listSize + CCSize{ 6.f, 6.f });
        listBg->setColor({ 12, 8, 26 });
        listBg->setOpacity(220);
        listBg->setPosition({ 0.f, 6.f });
        m_content->addChild(listBg);

        m_list = ScrollLayer::create(listSize);
        m_list->setPosition({ -listSize.width / 2.f, 6.f - listSize.height / 2.f });
        m_content->addChild(m_list);
        refreshList();

        m_nameInput = geode::TextInput::create(170.f, "macro name");
        m_nameInput->setScale(0.8f);
        m_nameInput->setPosition({ -62.f, -78.f });
        m_content->addChild(m_nameInput);

        auto botMenu = CCMenu::create();
        botMenu->setPosition({ 0.f, 0.f });
        m_content->addChild(botMenu);
        auto saveBtn = styledButton("Save", menu_selector(MirageMenu::onSaveNamed), 66.f);
        saveBtn->setPosition({ 70.f, -78.f });
        botMenu->addChild(saveBtn);
        auto folderSpr = CCSprite::createWithSpriteFrameName("folderIcon_001.png");
        folderSpr->setScale(0.8f);
        auto folderBtn = CCMenuItemSpriteExtra::create(folderSpr, this, menu_selector(MirageMenu::onFolder));
        folderBtn->setPosition({ 128.f, -78.f });
        botMenu->addChild(folderBtn);

        m_status = CCLabelBMFont::create("", "bigFont.fnt");
        m_status->setScale(0.36f);
        m_status->setPosition({ 0.f, -104.f });
        m_content->addChild(m_status);
        refresh();
        animateIn();
    }

    // ---- Grind -------------------------------------------------------------
    void showGrind() {
        clearContent();
        m_back->setVisible(true);
        m_subtitle->setString("human grind");

        auto menu = CCMenu::create();
        menu->setPosition({ 0.f, 0.f });
        m_content->addChild(menu);

        m_grindSpr = makeSwitchNode();
        auto gitem = CCMenuItemSpriteExtra::create(m_grindSpr, this, menu_selector(MirageMenu::onGrindToggle));
        gitem->setPosition({ -120.f, 80.f });
        menu->addChild(gitem);
        auto glbl = CCLabelBMFont::create("Enable Human Grind", "bigFont.fnt");
        glbl->setScale(0.45f);
        glbl->setAnchorPoint({ 0.f, 0.5f });
        glbl->setPosition({ -102.f, 80.f });
        m_content->addChild(glbl);

        auto hlbl = CCLabelBMFont::create("Hard parts (%)  e.g.  0,34,71", "bigFont.fnt");
        hlbl->setScale(0.38f);
        hlbl->setAnchorPoint({ 0.f, 0.5f });
        hlbl->setOpacity(180);
        hlbl->setPosition({ -136.f, 36.f });
        m_content->addChild(hlbl);

        m_hardInput = geode::TextInput::create(210.f, "0,34,71");
        m_hardInput->setScale(0.85f);
        m_hardInput->setString(Mod::get()->getSettingValue<std::string>("grind-hard-parts"));
        m_hardInput->setPosition({ -28.f, 10.f });
        m_content->addChild(m_hardInput);

        auto applyBtn = styledButton("Apply", menu_selector(MirageMenu::onApplyHard), 70.f);
        applyBtn->setPosition({ 120.f, 10.f });
        menu->addChild(applyBtn);

        auto info = CCLabelBMFont::create(
            fmt::format("target attempts: {}", Mod::get()->getSettingValue<int64_t>("grind-attempts")).c_str(),
            "bigFont.fnt");
        info->setScale(0.38f);
        info->setOpacity(170);
        info->setPosition({ 0.f, -30.f });
        m_content->addChild(info);

        auto moreBtn = styledButton("All Settings", menu_selector(MirageMenu::onAllSettings), 130.f);
        moreBtn->setPosition({ 0.f, -74.f });
        menu->addChild(moreBtn);

        refreshGrind();
        animateIn();
    }

    // ---- Settings (in-menu, no Geode popup) --------------------------------
    void showSettings() {
        clearContent();
        m_back->setVisible(true);
        m_subtitle->setString("settings");

        auto menu = CCMenu::create();
        menu->setPosition({ 0.f, 0.f });
        m_content->addChild(menu);

        auto header = [&](const char* text, float x, float y) {
            auto l = CCLabelBMFont::create(text, "goldFont.fnt");
            l->setScale(0.42f);
            l->setAnchorPoint({ 0.f, 0.5f });
            l->setPosition({ x, y });
            m_content->addChild(l);
            auto u = CCLayerColor::create({ 190, 96, 234, 200 }, 150.f, 1.5f);
            u->ignoreAnchorPointForPosition(false);
            u->setAnchorPoint({ 0.f, 0.5f });
            u->setPosition({ x, y - 11.f });
            m_content->addChild(u);
        };
        auto boolRow = [&](const char* text, const char* key, float x, float y) {
            auto sw = makeSwitchNode();
            auto item = CCMenuItemSpriteExtra::create(sw, this, menu_selector(MirageMenu::onBoolToggle));
            item->setPosition({ x, y });
            item->setUserObject(CCString::create(key));
            setSwitch(sw, Mod::get()->getSettingValue<bool>(key));
            menu->addChild(item);
            auto l = CCLabelBMFont::create(text, "bigFont.fnt");
            l->setScale(0.36f);
            l->setAnchorPoint({ 0.f, 0.5f });
            l->setPosition({ x + 18.f, y });
            m_content->addChild(l);
        };
        auto field = [&](const char* text, std::function<std::string()> get,
                         std::function<void(std::string const&)> set,
                         const char* filter, int maxChars, float x, float y, float w) {
            auto l = CCLabelBMFont::create(text, "bigFont.fnt");
            l->setScale(0.34f);
            l->setAnchorPoint({ 0.f, 0.5f });
            l->setPosition({ x, y });
            m_content->addChild(l);
            auto in = geode::TextInput::create(w, text);
            in->setScale(0.74f);
            if (filter) in->setFilter(filter);
            if (maxChars > 0) in->setMaxCharCount(maxChars);
            in->setString(get());
            in->setCallback(set);
            in->setPosition({ x + 124.f, y });
            m_content->addChild(in);
        };

        // Tools
        header("TOOLS", -162.f, 96.f);
        boolRow("Noclip",          "noclip",          -162.f, 70.f);
        boolRow("Instant Respawn", "instant-respawn", -162.f, 44.f);
        boolRow("No Death Effect", "no-death-effect", -162.f, 18.f);

        header("MACRO", -162.f, -16.f);
        field("TPS",
            [] { return std::to_string(Mod::get()->getSettingValue<int64_t>("tps")); },
            [](std::string const& s) { try { Mod::get()->setSettingValue<int64_t>("tps", std::stoll(s)); } catch (...) {} },
            "0123456789", 4, -162.f, -40.f, 56.f);

        // Keys
        header("KEYS", 28.f, 96.f);
        auto keyGet = [](const char* k) { return [k] { return Mod::get()->getSettingValue<std::string>(k); }; };
        auto keySet = [](const char* k) { return [k](std::string const& s) { Mod::get()->setSettingValue<std::string>(k, s); }; };
        field("Record", keyGet("key-record"), keySet("key-record"), nullptr, 8, 28.f, 70.f, 84.f);
        field("Play",   keyGet("key-play"),   keySet("key-play"),   nullptr, 8, 28.f, 46.f, 84.f);
        field("Stop",   keyGet("key-stop"),   keySet("key-stop"),   nullptr, 8, 28.f, 22.f, 84.f);
        field("Menu",   keyGet("key-menu"),   keySet("key-menu"),   nullptr, 8, 28.f, -2.f, 84.f);
        animateIn();
    }

    void onBoolToggle(CCObject* sender) {
        auto item = static_cast<CCMenuItemSpriteExtra*>(sender);
        auto key = static_cast<CCString*>(item->getUserObject())->getCString();
        bool v = !Mod::get()->getSettingValue<bool>(key);
        Mod::get()->setSettingValue<bool>(key, v);
        setSwitch(static_cast<CCNode*>(item->getNormalImage()), v);
    }

    // ---- helpers -----------------------------------------------------------
    // A rounded panel with SMALL corner caps, so it renders correctly at small
    // sizes (the default 9-slice caps are ~26px and blow up under ~52px tall).
    static CCScale9Sprite* roundPanel(float corner = 11.f) {
        return CCScale9Sprite::create("square02b_001.png", { 0, 0, 80, 80 },
            { corner, corner, 80.f - 2 * corner, 80.f - 2 * corner });
    }

    static constexpr float SW_W = 28.f, SW_H = 14.f; // switch track size

    // An on/off switch built from two anti-aliased sprites: a capsule track and a
    // round knob. The capsule art is 2:1 so the knob ends stay perfectly round when
    // it's scaled down, and both are tinted (not redrawn) to flip state.
    CCNode* makeSwitchNode() {
        auto node = CCNode::create();
        node->setContentSize({ SW_W, SW_H });
        const float r = SW_H / 2.f;

        if (auto track = CCSprite::create("mirage-pill.png"_spr)) {
            track->setID("track");
            track->setPosition({ SW_W / 2.f, r });
            track->setScaleX(SW_W / track->getContentSize().width);
            track->setScaleY(SW_H / track->getContentSize().height);
            node->addChild(track);
        }
        if (auto knob = CCSprite::create("mirage-knob.png"_spr)) {
            knob->setID("knob");
            knob->setPosition({ r, r });
            knob->setScale((SW_H - 4.f) / knob->getContentSize().width);
            node->addChild(knob);
        }
        setSwitch(node, false);
        return node;
    }

    void setSwitch(CCNode* node, bool on) {
        if (!node) return;
        const float r = SW_H / 2.f;
        if (auto track = typeinfo_cast<CCSprite*>(node->getChildByID("track")))
            track->setColor(on ? ccColor3B{ 57, 150, 110 } : ccColor3B{ 44, 31, 64 });
        if (auto knob = typeinfo_cast<CCSprite*>(node->getChildByID("knob"))) {
            knob->setColor(on ? ccColor3B{ 158, 255, 209 } : ccColor3B{ 238, 238, 247 });
            knob->stopAllActions();
            knob->runAction(CCEaseSineOut::create(
                CCMoveTo::create(0.12f, { on ? SW_W - r : r, r })));
        }
    }

    // One consistent branded button used across every page.
    CCMenuItemSpriteExtra* styledButton(const char* text, SEL_MenuHandler cb, float w,
                                        float h = 28.f, ccColor3B col = { 90, 54, 156 }) {
        auto box = roundPanel(std::min(11.f, h / 2.f));
        box->setContentSize({ w, h });
        box->setColor(col);

        auto item = CCMenuItemSpriteExtra::create(box, this, cb);
        auto lbl = CCLabelBMFont::create(text, "goldFont.fnt");
        float ls = std::clamp(h * 0.017f, 0.3f, 0.46f);
        lbl->setScale(ls);
        lbl->limitLabelWidth(w - 12.f, ls, 0.1f);
        lbl->setPosition(box->getContentSize() / 2.f);
        box->addChild(lbl);
        return item;
    }

    void refresh() {
        using namespace mirage;
        setSwitch(m_recordSpr, g_mode == Mode::Recording);
        setSwitch(m_playSpr,   g_mode == Mode::Playing);
        if (!m_status) return;
        const char* word =
            g_mode == Mode::Recording ? "RECORDING" :
            g_mode == Mode::Playing   ? "PLAYING"   : "IDLE";
        ccColor3B col =
            g_mode == Mode::Recording ? ccColor3B{ 255, 110, 110 } :
            g_mode == Mode::Playing   ? ccColor3B{ 120, 235, 160 } : ccColor3B{ 205, 205, 220 };
        m_status->setString(fmt::format("{}   -   {} actions", word, g_tape.size()).c_str());
        m_status->setColor(col);
    }

    void refreshGrind() {
        setSwitch(m_grindSpr, Mod::get()->getSettingValue<bool>("grind"));
    }

    void refreshList() {
        if (!m_list) return;
        auto layer = m_list->m_contentLayer;
        layer->removeAllChildren();

        auto names = mirage::listMacros();
        const float rowH = 28.f;
        const float w = m_list->getContentSize().width;
        float total = std::max(m_list->getContentSize().height, names.size() * rowH);
        layer->setContentSize({ w, total });

        if (names.empty()) {
            auto empty = CCLabelBMFont::create("no saved macros yet", "bigFont.fnt");
            empty->setScale(0.4f);
            empty->setOpacity(120);
            empty->setPosition({ w / 2.f, total - 18.f });
            layer->addChild(empty);
        }

        for (size_t i = 0; i < names.size(); ++i) {
            auto row = CCMenu::create();
            row->setContentSize({ w, rowH });
            row->setPosition({ w / 2.f, total - (i + 0.5f) * rowH });

            auto rb = CCLayerColor::create({ 255, 255, 255, (GLubyte)(i % 2 ? 12 : 22) }, w - 6.f, rowH - 4.f);
            rb->ignoreAnchorPointForPosition(false);
            rb->setAnchorPoint({ 0.5f, 0.5f });
            row->addChild(rb);

            std::string display = std::filesystem::path(names[i]).stem().string();
            bool isGdr2 = names[i].size() >= 5 && names[i].substr(names[i].size() - 5) == ".gdr2";
            auto lbl = CCLabelBMFont::create((display + (isGdr2 ? " [gdr2]" : "")).c_str(), "bigFont.fnt");
            lbl->setAnchorPoint({ 0.f, 0.5f });
            lbl->setScale(0.42f);
            lbl->limitLabelWidth(210.f, 0.42f, 0.1f);
            lbl->setPosition({ -w / 2.f + 12.f, 0.f });
            row->addChild(lbl);

            auto loadBtn = styledButton("Load", menu_selector(MirageMenu::onLoadRow), 44.f, 20.f);
            loadBtn->setPosition({ w / 2.f - 64.f, 0.f });
            loadBtn->setUserObject(CCString::create(names[i]));
            row->addChild(loadBtn);

            auto trashSpr = CCSprite::createWithSpriteFrameName("GJ_deleteIcon_001.png");
            trashSpr->setScale(0.65f);
            auto trashBtn = CCMenuItemSpriteExtra::create(trashSpr, this, menu_selector(MirageMenu::onDeleteRow));
            trashBtn->setPosition({ w / 2.f - 18.f, 0.f });
            trashBtn->setUserObject(CCString::create(names[i]));
            row->addChild(trashBtn);

            layer->addChild(row);
        }
        m_list->scrollToTop();
    }

    // ---- callbacks ---------------------------------------------------------
    void onBack(CCObject*)        { showHome(); }
    void onNavMacros(CCObject*)   { showMacros(); }
    void onNavGrind(CCObject*)    { showGrind(); }
    void onNavSettings(CCObject*) { showSettings(); }
    void onAllSettings(CCObject*) { showSettings(); }

    void onRecordToggle(CCObject*) {
        if (mirage::g_mode == mirage::Mode::Recording) mirage::stop();
        else mirage::startRecording();
        refresh();
    }
    void onPlayToggle(CCObject*) {
        if (mirage::g_mode == mirage::Mode::Playing) mirage::stop();
        else mirage::startPlaying();
        refresh();
    }
    void onSaveNamed(CCObject*) {
        std::string name = m_nameInput->getString();
        if (name.empty()) name = "macro";
        mirage::saveAs(name);
        refreshList();
        Notification::create("Saved", NotificationIcon::Success)->show();
    }
    void onLoadRow(CCObject* sender) {
        auto str = static_cast<CCString*>(static_cast<CCNode*>(sender)->getUserObject());
        if (!str) return;
        bool ok = mirage::loadFile(str->getCString());
        refresh();
        Notification::create(ok ? "Loaded" : "Couldn't read that file",
            ok ? NotificationIcon::Success : NotificationIcon::Error)->show();
    }
    void onDeleteRow(CCObject* sender) {
        auto str = static_cast<CCString*>(static_cast<CCNode*>(sender)->getUserObject());
        if (!str) return;
        std::error_code ec;
        std::filesystem::remove(mirage::macrosDir() / str->getCString(), ec);
        refreshList();
    }
    void onFolder(CCObject*) {
        utils::file::openFolder(mirage::macrosDir());
    }
    void onGrindToggle(CCObject*) {
        bool now = !Mod::get()->getSettingValue<bool>("grind");
        Mod::get()->setSettingValue<bool>("grind", now);
        refreshGrind();
    }
    void onApplyHard(CCObject*) {
        Mod::get()->setSettingValue<std::string>("grind-hard-parts", m_hardInput->getString());
        Notification::create("Hard parts set", NotificationIcon::Success)->show();
    }

public:
    static MirageMenu* create() {
        auto ret = new MirageMenu();
        if (ret->init()) {
            ret->autorelease();
            return ret;
        }
        delete ret;
        return nullptr;
    }
};

void openMirageMenu() {
    if (auto m = MirageMenu::create()) m->show();
}

// ---------------------------------------------------------------------------
//  Pause-menu entry point
// ---------------------------------------------------------------------------
class $modify(MiragePauseLayer, PauseLayer) {
    void customSetup() {
        PauseLayer::customSetup();
        if (!Mod::get()->getSettingValue<bool>("pause-button")) return;

        auto spr = CCSprite::create("mirage-icon.png"_spr);
        if (!spr) return;
        spr->setScale(28.f / spr->getContentSize().width); // fit to a button size
        auto btn = CCMenuItemSpriteExtra::create(spr, this, menu_selector(MiragePauseLayer::onMirage));

        if (auto menu = this->getChildByID("right-button-menu")) {
            menu->addChild(btn);
            menu->updateLayout();
        }
        else {
            auto m = CCMenu::create();
            m->setID("mirage-menu"_spr);
            btn->setPosition({ 0.f, 0.f });
            m->addChild(btn);
            m->setPosition({ 40.f, 40.f });
            this->addChild(m);
        }
    }

    void onMirage(CCObject*) {
        openMirageMenu();
    }
};
