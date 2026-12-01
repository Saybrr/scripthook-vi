// ScriptHook VI phone logger: logs everything a plugin can see about the player's phone, to fill the gaps
// listed in docs/PHONE_LOGGER.md. It pairs with the hook's native call tracer (shvi\native_trace.txt),
// which logs what the game's own phone scripts call. This plugin logs, to <shvi>\phone_logger.log:
//
//   * the phone task (IS_PED_RUNNING_MOBILE_PHONE_TASK) going up and down;
//   * presses of phone-related controls (input_phone, input_viewfinder_take_photo, menu navigation);
//   * the local photo count (_GET_CURRENT_NUMBER_OF_LOCAL_PHOTOS) when it changes;
//   * which script programs start and stop running (every program the hook saw link, from shvi.log, plus
//     phone-like names), checked through static_ptr;
//   * snapshots of those programs' statics, diffed when the phone opens or closes, when a program starts,
//     and on a key (raw dumps go to <shvi>\phone_logger_dumps\);
//   * optional polls of UI events and of the unnamed `snapmatic` natives (phone_logger.ini);
//   * key-driven probes: the unnamed snapmatic natives and phone-position candidates, and a full
//     high-quality photo capture with its status codes.
//
// Keys (change them in phone_logger.ini): F5 mark, F6 statics diff now, F7 probe natives, F8 photo test.
// Everything here only reads, except the F7 and F8 probes and the opt-in polls, which call natives whose
// behaviour is not known yet (that is the point of them).
#include <shvi/platform.h>
#include <shvi/shvi.hpp>

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#if defined(_WIN32)
#  include <windows.h>
#endif

namespace {

using shvi::sdk::EngineHash;

// ------------------------------------------------------------------ names
// joaat of a lower-cased name: how the game hashes UI, control and app names.
std::uint32_t Joaat(const std::string& s) {
    std::uint32_t h = 0;
    for (char ch : s) {
        if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
        h += static_cast<std::uint8_t>(ch);
        h += h << 10;
        h ^= h >> 6;
    }
    h += h << 3;
    h ^= h >> 11;
    h += h << 15;
    return h;
}

// Phone-related names. All but the last group are literals the game's scripts use
// (nativedb/db/1794606036/names/script_hashes.tsv); the last group are guesses at program names.
const char* const kPhoneNames[] = {
    "phone", "cellphone", "cellphone_camera", "cellphone_1", "snapmatic", "open_snapmatic", "take_photo",
    "to_app_camera", "gallery", "to_gallery", "open_gallery", "ct_gallery", "to_app_gallery",
    "to_app_gallery_main", "to_app_gallery_grid", "to_app_gallery_media_modal", "to_app_gallery_action_sheet",
    "to_app_gallery_action_sheet_confirmation", "to_app_gallery_batch_delete",
    "to_app_gallery_batch_delete_confirmation", "phone_home_call", "phone_app_camera", "phone_app_gallery",
    "phone_app_gallery_grid", "phone_app_gallery_media_modal", "phone_app_gallery_action_sheet",
    "phone_app_gallery_action_sheet_confirmation", "phone_app_gallery_batch_delete",
    "phone_app_gallery_batch_delete_confirmation", "phone_app_social_media_feed", "phone_app_social_media_comments",
    "phone_app_social_media_media_modal", "phone_app_social_media_profile_other", "phone_app_text_messenger",
    "phone_app_text_messenger_chat", "phone_app_text_messenger_media_modal", "phone_app_contacts",
    "phone_app_contacts_all", "phone_app_contacts_details", "phone_app_contacts_dial", "phone_app_settings",
    "phone_app_settings_plugin", "phone_app_settings_wallpaper", "phone_app_settings_notifications",
    "phone_app_settings_ringtone", "phone_app_settings_unlock_screen", "phone_app_texture_display_only",
    "phone_app_news_main", "phone_app_news_article", "phone_app_crypto", "phone_app_dating_main",
    "phone_app_fitness_home", "phone_app_payment_main", "phone_app_property_management", "phone_app_taxi_main",
    "phone_app_vehicle_management_main", "phone_app_sandbox", "app_sandbox", "app_camera", "app_gallery",
    // guesses at program names (harmless when wrong: static_ptr just finds nothing)
    "cellphone_controller", "phone_controller", "phone_ui", "ui_phone", "appcamera", "appgallery",
    "social_media", "socialmedia", "text_messenger", "phone_manager", "cellphone_manager"};

// Controls (control group 0, action = joaat of the input name). Only input_phone is logged while the
// phone is down; the rest are logged while it is up.
const char* const kControls[] = {
    "input_phone", "input_viewfinder_take_photo", "input_game_menu_accept", "input_game_menu_cancel",
    "input_game_menu_up", "input_game_menu_down", "input_game_menu_left", "input_game_menu_right",
    "input_game_menu_tab_left", "input_game_menu_tab_right", "input_frontend_accept", "input_frontend_cancel",
    "input_context_a", "input_context_b", "input_attack", "input_aim"};

std::map<std::uint32_t, std::string>& Names() {
    static std::map<std::uint32_t, std::string> m;
    return m;
}
std::string NameOf(std::uint32_t h) {
    char b[16];
    std::snprintf(b, sizeof(b), "0x%08X", h);
    auto it = Names().find(h);
    return it == Names().end() ? std::string(b) : it->second + " (" + b + ")";
}

// ------------------------------------------------------------------ config
struct Config {
    std::uint32_t keyMark = 0x74, keyStatics = 0x75, keyProbe = 0x76, keyPhoto = 0x77;  // F5..F8
    bool pollUiEvents = false;    // EVENTS_UI_IS_PENDING / PEEK_MESSAGE each frame for the phone names
    bool pollUnnamed = false;     // the three BOOL snapmatic natives, every half second, for the phone names
    bool probeAction = false;     // F7 also calls the void _0xB256518B77DAB261 with probe_action_hash
    std::uint32_t probeActionHash = 0;
    std::uint32_t staticsBytes = 4096;
    bool dumpStatics = true;      // raw .bin dumps next to the log
    std::vector<std::uint32_t> extraPrograms, extraHashes;
};

const char* kDefaultIni =
    "# ScriptHook VI phone logger settings. Lines are key = value; '#' starts a comment.\n"
    "# Keys are Windows virtual-key codes (0x74 = F5 ... 0x7B = F12).\n"
    "key_mark = 0x74\n"
    "key_statics = 0x75\n"
    "key_probe = 0x76\n"
    "key_photo = 0x77\n"
    "# Poll UI events every frame (EVENTS_UI_IS_PENDING, then PEEK_MESSAGE without popping) for the phone names.\n"
    "# The names of these natives are uncertain (guide-order-conflict), so this is off by default.\n"
    "poll_ui_events = 0\n"
    "# Poll _0xDBAB40D05DCF1C47, _0x7DA0B9A687078D28, _0x0AEFBBF666EBA88C (BOOL, one hash argument) for the\n"
    "# phone names every half second. Turn on once the native trace shows they only query.\n"
    "poll_unnamed = 0\n"
    "# F7 normally calls only the BOOL natives and the position candidates. With probe_action = 1 it also calls\n"
    "# _0xB256518B77DAB261(probe_action_hash) once, which may open or close an app.\n"
    "probe_action = 0\n"
    "probe_action_hash = snapmatic\n"
    "# Bytes of each program's statics to snapshot and diff, and whether to write raw dumps.\n"
    "statics_bytes = 4096\n"
    "dump_statics = 1\n"
    "# More program name hashes to watch (comma separated; names or 0x hex), e.g. from native_trace.log.\n"
    "programs =\n"
    "# More hashes to try in the probes and polls (names or 0x hex).\n"
    "hashes =\n";

std::uint32_t ParseHash(std::string s) {
    while (!s.empty() && (s.back() == ' ' || s.back() == '\r' || s.back() == '\t')) s.pop_back();
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.erase(s.begin());
    if (s.empty()) return 0;
    if (s.size() > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X'))
        return static_cast<std::uint32_t>(std::strtoull(s.c_str() + 2, nullptr, 16));
    std::uint32_t h = Joaat(s);
    Names().emplace(h, s);
    return h;
}

std::vector<std::uint32_t> ParseList(const std::string& v) {
    std::vector<std::uint32_t> out;
    std::stringstream ss(v);
    for (std::string item; std::getline(ss, item, ',');)
        if (std::uint32_t h = ParseHash(item)) out.push_back(h);
    return out;
}

Config LoadConfig(const std::string& dir) {
    Config c;
    std::ifstream in(dir + "phone_logger.ini");
    if (!in) {
        std::ofstream(dir + "phone_logger.ini") << kDefaultIni;
        return c;
    }
    for (std::string line; std::getline(in, line);) {
        if (auto h = line.find('#'); h != std::string::npos) line.erase(h);
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = line.substr(0, eq), v = line.substr(eq + 1);
        while (!k.empty() && (k.back() == ' ' || k.back() == '\t')) k.pop_back();
        while (!k.empty() && (k.front() == ' ' || k.front() == '\t')) k.erase(k.begin());
        std::string vt = v;
        while (!vt.empty() && (vt.front() == ' ' || vt.front() == '\t')) vt.erase(vt.begin());
        auto num = [&] { return static_cast<std::uint32_t>(std::strtoul(vt.c_str(), nullptr, 0)); };
        if (k == "key_mark") c.keyMark = num();
        else if (k == "key_statics") c.keyStatics = num();
        else if (k == "key_probe") c.keyProbe = num();
        else if (k == "key_photo") c.keyPhoto = num();
        else if (k == "poll_ui_events") c.pollUiEvents = num() != 0;
        else if (k == "poll_unnamed") c.pollUnnamed = num() != 0;
        else if (k == "probe_action") c.probeAction = num() != 0;
        else if (k == "probe_action_hash") c.probeActionHash = ParseHash(vt);
        else if (k == "statics_bytes") c.staticsBytes = std::min<std::uint32_t>(num(), 1u << 16);
        else if (k == "dump_statics") c.dumpStatics = num() != 0;
        else if (k == "programs") c.extraPrograms = ParseList(vt);
        else if (k == "hashes") c.extraHashes = ParseList(vt);
    }
    return c;
}

// ------------------------------------------------------------------ log
std::string g_dir;
std::FILE* g_log = nullptr;
std::FILE* g_staticsLog = nullptr;  // statics diffs are noisy: they get their own file
std::uint32_t g_frame = 0;

std::string Stamp() {
    using namespace std::chrono;
    auto now = system_clock::now();
    std::time_t t = system_clock::to_time_t(now);
    std::tm tm{};
#if defined(_WIN32)
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    int ms = static_cast<int>(duration_cast<milliseconds>(now.time_since_epoch()).count() % 1000);
    char b[32];
    std::snprintf(b, sizeof(b), "%02d:%02d:%02d.%03d", tm.tm_hour, tm.tm_min, tm.tm_sec, ms);
    return b;
}

// Writes one line to phone_logger.log; `alsoShvi` copies it to shvi.log (for the events that matter).
void Log(bool alsoShvi, const char* fmt, ...) {
    char body[1600];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(body, sizeof(body), fmt, ap);
    va_end(ap);
    if (g_log) {
        std::fprintf(g_log, "%s\tframe %u\t%s\n", Stamp().c_str(), g_frame, body);
        std::fflush(g_log);
    }
    if (alsoShvi) {
        std::string s = std::string("phone_logger: ") + body;
        shvi::api()->log(s.c_str());
    }
}

// Same, to phone_logger_statics.log.
void StaticsLog(const char* fmt, ...) {
    char body[1600];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(body, sizeof(body), fmt, ap);
    va_end(ap);
    if (g_staticsLog) {
        std::fprintf(g_staticsLog, "%s\tframe %u\t%s\n", Stamp().c_str(), g_frame, body);
        std::fflush(g_staticsLog);
    }
}

std::string Hex(const std::uint8_t* b, std::size_t n) {
    static const char* d = "0123456789abcdef";
    std::string o;
    for (std::size_t i = 0; i < n; ++i) {
        if (i && i % 8 == 0) o.push_back('_');
        o.push_back(d[b[i] >> 4]);
        o.push_back(d[b[i] & 15]);
    }
    return o;
}

// ------------------------------------------------------------------ natives
// One native call with raw 8-byte cells; returns the return slots (zeros when unbound or blocked).
const std::uint64_t* Call(std::uint64_t hash, std::initializer_list<std::uint64_t> cells) {
    const shvi_api* a = shvi::api();
    a->native_init(hash);
    for (std::uint64_t c : cells) a->native_push64(c);
    return a->native_call();
}
bool Bool(const std::uint64_t* r) { return (r[0] & 0xFF) != 0; }

constexpr std::uint64_t kPlayerPed = EngineHash("PLAYER_PED_ID");
constexpr std::uint64_t kPhoneTask = EngineHash("IS_PED_RUNNING_MOBILE_PHONE_TASK");
constexpr std::uint64_t kJustPressed = EngineHash("IS_CONTROL_JUST_PRESSED");
constexpr std::uint64_t kPhotoCount = EngineHash("_GET_CURRENT_NUMBER_OF_LOCAL_PHOTOS");
constexpr std::uint64_t kBeginPhoto = EngineHash("BEGIN_TAKE_HIGH_QUALITY_PHOTO");
constexpr std::uint64_t kTakeStatus = EngineHash("GET_STATUS_OF_TAKE_HIGH_QUALITY_PHOTO");
constexpr std::uint64_t kSavePhoto = EngineHash("SAVE_HIGH_QUALITY_PHOTO");
constexpr std::uint64_t kSaveStatus = EngineHash("GET_STATUS_OF_SAVE_HIGH_QUALITY_PHOTO");
constexpr std::uint64_t kFreePhoto = EngineHash("FREE_MEMORY_FOR_HIGH_QUALITY_PHOTO");
constexpr std::uint64_t kSortPhotos = EngineHash("QUEUE_OPERATION_TO_CREATE_SORTED_LIST_OF_PHOTOS");
constexpr std::uint64_t kUiPending = EngineHash("EVENTS_UI_IS_PENDING");
constexpr std::uint64_t kUiPeek = EngineHash("EVENTS_UI_PEEK_MESSAGE");
constexpr std::uint64_t kUnnamedVoid = EngineHash("_0xB256518B77DAB261");
constexpr std::uint64_t kUnnamedBool[] = {EngineHash("_0xDBAB40D05DCF1C47"), EngineHash("_0x7DA0B9A687078D28"),
                                          EngineHash("_0x0AEFBBF666EBA88C")};
const char* const kUnnamedBoolNames[] = {"_0xDBAB40D05DCF1C47", "_0x7DA0B9A687078D28", "_0x0AEFBBF666EBA88C"};
constexpr std::uint64_t kPhonePosA = EngineHash("_0x2E5604C482904422");  // GET_MOBILE_PHONE_POSITION candidate
constexpr std::uint64_t kPhonePosB = EngineHash("_0x4FB74118B6329EAD");  // GET_MOBILE_PHONE_RENDER_ID candidate

void LogBindings() {
    const char* names[] = {"PLAYER_PED_ID", "IS_PED_RUNNING_MOBILE_PHONE_TASK", "IS_CONTROL_JUST_PRESSED",
                           "_GET_CURRENT_NUMBER_OF_LOCAL_PHOTOS", "BEGIN_TAKE_HIGH_QUALITY_PHOTO",
                           "GET_STATUS_OF_TAKE_HIGH_QUALITY_PHOTO", "SAVE_HIGH_QUALITY_PHOTO",
                           "GET_STATUS_OF_SAVE_HIGH_QUALITY_PHOTO", "FREE_MEMORY_FOR_HIGH_QUALITY_PHOTO",
                           "QUEUE_OPERATION_TO_CREATE_SORTED_LIST_OF_PHOTOS", "EVENTS_UI_IS_PENDING",
                           "EVENTS_UI_PEEK_MESSAGE", "_0xB256518B77DAB261", "_0xDBAB40D05DCF1C47",
                           "_0x7DA0B9A687078D28", "_0x0AEFBBF666EBA88C", "_0x2E5604C482904422",
                           "_0x4FB74118B6329EAD"};
    std::string missing;
    int bound = 0;
    for (const char* n : names) {
        if (shvi::native_exists(n)) ++bound;
        else missing += std::string(missing.empty() ? "" : ", ") + n;
    }
    Log(true, "natives bound: %d of %zu%s%s", bound, sizeof(names) / sizeof(names[0]),
        missing.empty() ? "" : "; missing: ", missing.c_str());
    if (!missing.empty())
        Log(true, "install nativedb\\db\\<build>\\native_table_full.json as shvi\\natives\\<build>.json for the full set");
}

// ------------------------------------------------------------------ statics
#if defined(_WIN32)
bool SehCopy(void* dst, const void* src, std::size_t n) {
    __try {
        std::memcpy(dst, src, n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
#endif

// Copies up to n bytes from p in 4 KiB steps, stopping at the first unreadable step.
std::size_t ReadMemory(std::uintptr_t p, std::uint8_t* out, std::size_t n) {
#if defined(_WIN32)
    std::size_t done = 0;
    while (done < n) {
        std::size_t step = std::min<std::size_t>(n - done, 4096 - ((p + done) & 4095));
        if (!SehCopy(out + done, reinterpret_cast<const void*>(p + done), step)) break;
        done += step;
    }
    return done;
#else
    (void)p; (void)out; (void)n;
    return 0;  // statics exist only in the real game
#endif
}

struct ProgramWatch {
    std::uint32_t hash = 0;
    bool running = false;
    std::uintptr_t statics = 0;
    std::vector<std::uint8_t> snapshot;
};

std::vector<ProgramWatch> g_programs;
std::uint32_t g_snapshotId = 0;

void WriteDump(const ProgramWatch& p, std::uint32_t id) {
#if defined(_WIN32)
    std::string dir = g_dir + "phone_logger_dumps\\";
    CreateDirectoryA(dir.c_str(), nullptr);
    char name[64];
    std::snprintf(name, sizeof(name), "%04u_%08X.bin", id, p.hash);
    std::ofstream(dir + name, std::ios::binary).write(reinterpret_cast<const char*>(p.snapshot.data()),
                                                      static_cast<std::streamsize>(p.snapshot.size()));
#else
    (void)p; (void)id;
#endif
}

// Snapshots the statics of every running watched program and logs the 32-bit words that changed since
// that program's previous snapshot.
void SnapshotStatics(const Config& cfg, const char* reason) {
    ++g_snapshotId;
    int programs = 0;
    for (auto& p : g_programs) {
        if (!p.running) continue;
        void* s = shvi::static_ptr(p.hash, 0, 0);
        if (!s) continue;
        std::vector<std::uint8_t> now(cfg.staticsBytes);
        now.resize(ReadMemory(reinterpret_cast<std::uintptr_t>(s), now.data(), now.size()));
        if (now.empty()) continue;
        ++programs;
        bool moved = reinterpret_cast<std::uintptr_t>(s) != p.statics;
        bool first = p.snapshot.empty() || moved;
        if (first) {
            StaticsLog("statics #%u %s: first snapshot of %s at %p, %zu bytes", g_snapshotId, reason,
                NameOf(p.hash).c_str(), s, now.size());
        } else {
            int changed = 0;
            std::size_t n = std::min(now.size(), p.snapshot.size()) / 4;
            for (std::size_t i = 0; i < n; ++i) {
                std::uint32_t a, b;
                std::memcpy(&a, &p.snapshot[i * 4], 4);
                std::memcpy(&b, &now[i * 4], 4);
                if (a == b) continue;
                if (++changed <= 64)
                    StaticsLog("statics #%u %s: %s +0x%zX: 0x%08X -> 0x%08X", g_snapshotId, reason,
                        NameOf(p.hash).c_str(), i * 4, a, b);
            }
            if (changed)
                StaticsLog("statics #%u %s: %s: %d words changed%s", g_snapshotId, reason, NameOf(p.hash).c_str(),
                    changed, changed > 64 ? " (first 64 listed)" : "");
        }
        p.statics = reinterpret_cast<std::uintptr_t>(s);
        p.snapshot = std::move(now);
        // Raw dumps: each program's first snapshot, and every snapshot taken with the key.
        if (cfg.dumpStatics && (first || std::strcmp(reason, "key") == 0)) WriteDump(p, g_snapshotId);
    }
    StaticsLog("statics #%u %s: %d running programs snapshotted", g_snapshotId, reason, programs);
    Log(false, "statics snapshot #%u (%s): %d programs, diff in phone_logger_statics.log", g_snapshotId, reason,
        programs);
}

// Program hashes from "gta6: script linked ... name 0x%08X" lines in shvi.log (programs link at load,
// before plugins start), plus the phone names and the ini's programs.
void BuildProgramList(const Config& cfg) {
    std::set<std::uint32_t> hashes;
    std::ifstream in(g_dir + "shvi.log");
    std::size_t linked = 0;
    for (std::string line; std::getline(in, line);) {
        auto k = line.find("script linked");
        if (k == std::string::npos) continue;
        auto n = line.find(" name 0x", k);
        if (n == std::string::npos) continue;
        hashes.insert(static_cast<std::uint32_t>(std::strtoul(line.c_str() + n + 8, nullptr, 16)));
        ++linked;
    }
    for (const char* name : kPhoneNames) hashes.insert(Joaat(name));
    for (auto h : cfg.extraPrograms) hashes.insert(h);
    for (auto h : hashes) {
        ProgramWatch w;
        w.hash = h;
        g_programs.push_back(w);
    }
    Log(true, "watching %zu programs (%zu from the hook's link log)", g_programs.size(), linked);
}

// ------------------------------------------------------------------ keys
std::atomic<int> g_keyMark{0}, g_keyStatics{0}, g_keyProbe{0}, g_keyPhoto{0};
Config g_cfg;

void OnKey(std::uint32_t vk, int isDown, void*) {
    if (!isDown) return;
    if (vk == g_cfg.keyMark) ++g_keyMark;
    else if (vk == g_cfg.keyStatics) ++g_keyStatics;
    else if (vk == g_cfg.keyProbe) ++g_keyProbe;
    else if (vk == g_cfg.keyPhoto) ++g_keyPhoto;
}

// ------------------------------------------------------------------ probes
std::vector<std::uint32_t> ProbeHashes() {
    std::vector<std::uint32_t> v;
    for (const char* n : {"snapmatic", "cellphone", "phone", "cellphone_camera", "phone_app_camera", "gallery",
                          "phone_app_gallery", "phone_app_social_media_feed", "phone_app_text_messenger",
                          "phone_app_texture_display_only", "app_sandbox", "phone_app_settings"})
        v.push_back(Joaat(n));
    for (auto h : g_cfg.extraHashes) v.push_back(h);
    return v;
}

void ProbeNatives(shvi_entity_ref ped) {
    Log(true, "probe: calling the unnamed snapmatic natives and phone-position candidates");
    for (std::uint32_t h : ProbeHashes()) {
        std::string line;
        for (int i = 0; i < 3; ++i) {
            const std::uint64_t* r = Call(kUnnamedBool[i], {h});
            char b[96];
            std::snprintf(b, sizeof(b), "%s%s=0x%llX", i ? ", " : "", kUnnamedBoolNames[i],
                          static_cast<unsigned long long>(r[0]));
            line += b;
        }
        Log(false, "probe %s: %s", NameOf(h).c_str(), line.c_str());
    }
    if (g_cfg.probeAction && g_cfg.probeActionHash) {
        Call(kUnnamedVoid, {g_cfg.probeActionHash});
        Log(true, "probe: called _0xB256518B77DAB261(%s); watch what the phone does", NameOf(g_cfg.probeActionHash).c_str());
    }
    alignas(16) std::uint8_t buf[64];
    std::memset(buf, 0, sizeof(buf));
    Call(kPhonePosA, {ped.lo, ped.hi, shvi_p2u(buf)});
    Log(false, "probe _0x2E5604C482904422(player ped, &buf): buf = %s", Hex(buf, sizeof(buf)).c_str());
    std::memset(buf, 0, sizeof(buf));
    Call(kPhonePosA, {0, 0, shvi_p2u(buf)});
    Log(false, "probe _0x2E5604C482904422(0, 0, &buf): buf = %s", Hex(buf, sizeof(buf)).c_str());
    for (std::uint64_t a0 : {0ull, 1ull, 2ull, 3ull}) {
        std::memset(buf, 0, sizeof(buf));
        Call(kPhonePosB, {a0, shvi_p2u(buf)});
        Log(false, "probe _0x4FB74118B6329EAD(%llu, &buf): buf = %s", static_cast<unsigned long long>(a0),
            Hex(buf, sizeof(buf)).c_str());
    }
    float f[3];
    std::memcpy(f, buf, sizeof(f));
    Log(false, "probe: last buffer as floats %g %g %g", static_cast<double>(f[0]), static_cast<double>(f[1]),
        static_cast<double>(f[2]));
}

// The high-quality photo test runs over several frames: begin, poll, save, poll, free.
struct PhotoTest {
    int stage = 0;  // 0 idle, 1 taking, 2 saving
    std::uint32_t startFrame = 0;
    std::int64_t lastStatus = -999;
};
PhotoTest g_photo;

void PhotoStep() {
    if (g_photo.stage == 0) return;
    std::uint32_t age = g_frame - g_photo.startFrame;
    std::uint64_t statusNative = g_photo.stage == 1 ? kTakeStatus : kSaveStatus;
    auto status = static_cast<std::int32_t>(Call(statusNative, {})[0]);
    if (status != g_photo.lastStatus) {
        Log(true, "photo test: %s status %d after %u frames", g_photo.stage == 1 ? "take" : "save", status, age);
        g_photo.lastStatus = status;
    }
    bool timeout = age > 900;  // ~15 s at 60 fps
    // GTA V's codes: 0 = in progress, 1 = done, 2 = failed. Treat anything but 0 as finished.
    if (status != 0 || timeout) {
        if (g_photo.stage == 1) {
            const std::uint64_t* r = Call(kSavePhoto, {0});
            Log(true, "photo test: SAVE_HIGH_QUALITY_PHOTO(false) -> 0x%llX%s", static_cast<unsigned long long>(r[0]),
                timeout ? " (take status timed out)" : "");
            g_photo.stage = 2;
            g_photo.startFrame = g_frame;
            g_photo.lastStatus = -999;
        } else {
            Call(kFreePhoto, {});
            const std::uint64_t* q = Call(kSortPhotos, {});
            auto count = static_cast<std::int32_t>(Call(kPhotoCount, {})[0]);
            Log(true, "photo test: done%s; freed memory; sorted-list request 0x%llX; local photos now %d. Look for "
                      "FILE_WRITE_OPEN lines in native_trace.log around this time",
                timeout ? " (save status timed out)" : "", static_cast<unsigned long long>(q[0]), count);
            g_photo.stage = 0;
        }
    }
}

// ------------------------------------------------------------------ main loop
void ScriptMain(void*) {
    LogBindings();
    BuildProgramList(g_cfg);
    std::vector<std::uint32_t> controls;
    for (const char* n : kControls) {
        controls.push_back(Joaat(n));
        Names().emplace(Joaat(n), n);
    }
    const std::vector<std::uint32_t> probes = ProbeHashes();
    std::map<std::uint32_t, bool> uiPending;
    std::map<std::pair<int, std::uint32_t>, std::uint64_t> unnamedLast;
    int phone0 = -1, phone1 = -1;
    std::int32_t photos = -1;
    std::size_t programCursor = 0;
    int markCount = 0;
    bool snapshotPending = true;  // a first snapshot once programs have been scanned
    std::uint32_t firstFullScan = 0;

    for (;;) {
        ++g_frame;
        shvi_entity_ref ped{};
        {
            const std::uint64_t* r = Call(kPlayerPed, {});
            ped.lo = r[0];
            ped.hi = r[1];
        }
        bool havePed = ped.lo || ped.hi;

        // Phone task, both values of its second argument (meaning unknown).
        if (havePed) {
            int p0 = Bool(Call(kPhoneTask, {ped.lo, ped.hi, 0})) ? 1 : 0;
            int p1 = Bool(Call(kPhoneTask, {ped.lo, ped.hi, 1})) ? 1 : 0;
            if (p0 != phone0 || p1 != phone1) {
                Log(true, "phone task: IS_PED_RUNNING_MOBILE_PHONE_TASK(player, false) = %d, (player, true) = %d", p0, p1);
                if (phone0 != -1) SnapshotStatics(g_cfg, (p0 || p1) ? "phone-up" : "phone-down");
                phone0 = p0;
                phone1 = p1;
            }
        }
        bool phoneUp = phone0 == 1 || phone1 == 1;

        // Controls: input_phone always, the rest while the phone is up.
        for (std::size_t i = 0; i < controls.size(); ++i) {
            if (i > 0 && !phoneUp) break;
            if (Bool(Call(kJustPressed, {0, controls[i]}))) Log(false, "control: %s just pressed", kControls[i]);
        }

        // UI events (opt-in).
        if (g_cfg.pollUiEvents) {
            for (std::uint32_t h : probes) {
                bool pending = Bool(Call(kUiPending, {h}));
                bool& last = uiPending[h];
                if (pending && !last) {
                    alignas(16) std::uint8_t buf[256];
                    std::memset(buf, 0, sizeof(buf));
                    const std::uint64_t* r = Call(kUiPeek, {h, shvi_p2u(buf)});
                    Log(true, "ui event pending: %s; peek -> 0x%llX data %s", NameOf(h).c_str(),
                        static_cast<unsigned long long>(r[0]), Hex(buf, 96).c_str());
                } else if (!pending && last) {
                    Log(false, "ui event cleared: %s", NameOf(h).c_str());
                }
                last = pending;
            }
        }

        // Programs: a slice per frame, so every program is checked about once a second.
        if (!g_programs.empty()) {
            std::size_t slice = g_programs.size() / 60 + 1;
            for (std::size_t k = 0; k < slice; ++k, ++programCursor) {
                if (programCursor >= g_programs.size()) {
                    programCursor = 0;
                    if (!firstFullScan) firstFullScan = g_frame;
                }
                auto& p = g_programs[programCursor];
                bool running = shvi::static_ptr(p.hash, 0, 0) != nullptr;
                if (running != p.running) {
                    p.running = running;
                    if (firstFullScan) {
                        Log(true, "program %s: %s", NameOf(p.hash).c_str(), running ? "started" : "stopped");
                        if (running) snapshotPending = true;
                    }
                }
            }
            if (firstFullScan && firstFullScan == g_frame) {
                std::string list;
                int n = 0;
                for (auto& p : g_programs)
                    if (p.running) {
                        list += (n++ ? ", " : "") + NameOf(p.hash);
                    }
                Log(false, "programs running at start (%d): %s", n, list.c_str());
            }
        }
        if (snapshotPending && firstFullScan) {
            SnapshotStatics(g_cfg, "program-start");
            snapshotPending = false;
        }

        // Every half second: photo count and the opt-in unnamed polls.
        if (g_frame % 30 == 0) {
            auto c = static_cast<std::int32_t>(Call(kPhotoCount, {})[0]);
            if (c != photos) {
                Log(true, "local photos: %d", c);
                photos = c;
            }
            if (g_cfg.pollUnnamed) {
                for (int i = 0; i < 3; ++i)
                    for (std::uint32_t h : probes) {
                        std::uint64_t v = Call(kUnnamedBool[i], {h})[0];
                        auto key = std::make_pair(i, h);
                        auto it = unnamedLast.find(key);
                        if (it == unnamedLast.end() || it->second != v)
                            Log(false, "poll %s(%s) = 0x%llX", kUnnamedBoolNames[i], NameOf(h).c_str(),
                                static_cast<unsigned long long>(v));
                        unnamedLast[key] = v;
                    }
            }
        }

        // Keys.
        for (; g_keyMark > 0; --g_keyMark) Log(true, "==================== MARK %d ====================", ++markCount);
        for (; g_keyStatics > 0; --g_keyStatics) SnapshotStatics(g_cfg, "key");
        for (; g_keyProbe > 0; --g_keyProbe) ProbeNatives(ped);
        for (; g_keyPhoto > 0; --g_keyPhoto) {
            if (g_photo.stage) { Log(false, "photo test already running"); continue; }
            const std::uint64_t* r = Call(kBeginPhoto, {});
            Log(true, "photo test: BEGIN_TAKE_HIGH_QUALITY_PHOTO -> 0x%llX", static_cast<unsigned long long>(r[0]));
            g_photo.stage = 1;
            g_photo.startFrame = g_frame;
            g_photo.lastStatus = -999;
        }
        PhotoStep();

        shvi::wait(0);
    }
}

}  // namespace

extern "C" SHVI_PLUGIN_EXPORT int shvi_plugin_load(const shvi_api* a) {
    if (!shvi_api_compatible(a)) return SHVI_E_ABI_MISMATCH;
    shvi::api() = a;
    char dir[1024];
    if (!shvi_mod_data_dir(dir, sizeof(dir))) dir[0] = 0;
    g_dir = dir;
    for (const char* n : kPhoneNames) Names().emplace(Joaat(n), n);
    g_cfg = LoadConfig(g_dir);
    std::string path = g_dir + "phone_logger.log";
    std::rename(path.c_str(), (g_dir + "phone_logger.prev.log").c_str());
    g_log = std::fopen(path.c_str(), "w");
    std::string spath = g_dir + "phone_logger_statics.log";
    std::rename(spath.c_str(), (g_dir + "phone_logger_statics.prev.log").c_str());
    g_staticsLog = std::fopen(spath.c_str(), "w");
    Log(true, "started on %s build %u (ABI %u.%u); log %s", a->game_name(), a->game_build(), a->abi_major,
        a->abi_minor, path.c_str());
    Log(false, "keys: mark 0x%X, statics 0x%X, probe 0x%X, photo 0x%X; poll_ui_events %d, poll_unnamed %d",
        g_cfg.keyMark, g_cfg.keyStatics, g_cfg.keyProbe, g_cfg.keyPhoto, g_cfg.pollUiEvents, g_cfg.pollUnnamed);
    int rc = a->keyboard_register(&OnKey, nullptr);
    if (rc != SHVI_OK) return rc;
    return a->script_register(SHVI_THIS_MODULE, ScriptMain, nullptr);
}
