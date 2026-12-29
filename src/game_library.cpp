#include "game_library.hpp"
#include "hotkey.hpp"
#include "sha256.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <system_error>
#include <vector>

#ifdef _MSC_VER
#pragma warning(push, 0)
#endif
#include "json.hpp"
#ifdef _MSC_VER
#pragma warning(pop)
#endif

namespace oldbox {
namespace {

namespace fs = std::filesystem;
// ordered_json: object keys keep their insertion order on disk.  The default
// std::map-backed json sorts every object alphabetically, so one launcher
// save reshuffled the whole library.json and buried real edits in noise.
using json = nlohmann::ordered_json;

constexpr std::uint64_t kWholeFileLimit = 8ull * 1024 * 1024;
constexpr std::uint64_t kSampleWindow = 1024ull * 1024;

std::string lower_ascii(std::string text) {
    for (char& c : text) c = char(std::tolower(static_cast<unsigned char>(c)));
    return text;
}

std::string extension_lower(const std::string& path) {
    std::string ext = fs::path(path).extension().string();
    for (char& c : ext) c = char(std::tolower(static_cast<unsigned char>(c)));
    return ext;
}

std::string absolute_path(const std::string& path) {
    std::error_code ec;
    fs::path p = fs::weakly_canonical(path, ec);
    if (ec) p = fs::absolute(path, ec);
    return p.string();
}

bool is_floppy_extension(const std::string& path) {
    const std::string ext = extension_lower(path);
    return ext == ".img" || ext == ".ima";
}

// ---- JSON helpers ------------------------------------------------------
std::string jstring(const json& j, const char* key, const std::string& fallback = {}) {
    if (j.is_object() && j.contains(key) && j[key].is_string()) return j[key].get<std::string>();
    return fallback;
}
int jint(const json& j, const char* key, int fallback = 0) {
    if (j.is_object() && j.contains(key) && j[key].is_number_integer()) return j[key].get<int>();
    return fallback;
}
bool jbool(const json& j, const char* key, bool fallback = false) {
    if (j.is_object() && j.contains(key) && j[key].is_boolean()) return j[key].get<bool>();
    return fallback;
}
std::vector<std::string> jstrings(const json& j, const char* key) {
    std::vector<std::string> out;
    if (j.is_object() && j.contains(key) && j[key].is_array())
        for (const auto& v : j[key])
            if (v.is_string()) out.push_back(v.get<std::string>());
    return out;
}

json dump_file_to_json(const DumpFile& f) {
    return json{{"role", f.role}, {"name", f.name}, {"size", f.size}, {"sample_sha256", f.sample_sha256}};
}

DumpFile dump_file_from_json(const json& j) {
    DumpFile f;
    f.role = jstring(j, "role");
    f.name = jstring(j, "name");
    f.size = j.contains("size") && j["size"].is_number_unsigned() ? j["size"].get<std::uint64_t>() : 0;
    f.sample_sha256 = jstring(j, "sample_sha256");
    return f;
}

json dump_to_json(const DumpRecord& d) {
    json files = json::array();
    for (const DumpFile& f : d.files) files.push_back(dump_file_to_json(f));
    return json{{"id", d.id}, {"label", d.label}, {"media", d.media}, {"format", d.format},
                {"fingerprint", d.fingerprint}, {"bootable", d.bootable}, {"files", files}};
}

DumpRecord dump_from_json(const json& j) {
    DumpRecord d;
    d.id = jstring(j, "id");
    d.label = jstring(j, "label");
    d.media = jstring(j, "media");
    d.format = jstring(j, "format");
    d.fingerprint = jstring(j, "fingerprint");
    d.bootable = jbool(j, "bootable");
    if (j.contains("files") && j["files"].is_array())
        for (const auto& f : j["files"]) d.files.push_back(dump_file_from_json(f));
    return d;
}

json game_to_json(const GameRecord& g) {
    json dumps = json::array();
    for (const DumpRecord& d : g.dumps) dumps.push_back(dump_to_json(d));
    json req = json{{"os", g.os}, {"install_mb", g.install_mb}, {"requires_hdd", g.requires_hdd}};
    std::string legacy_disc = g.disc;
    if (legacy_disc.empty() && !g.discs.empty()) legacy_disc = g.discs.front().path;
    json discs = json::array();
    for (const DiscArtwork& disc : g.discs)
        discs.push_back(json{{"label", disc.label}, {"path", disc.path}});
    // Key order below matches the seeded library.json; keep it in sync so
    // saves stay byte-stable for untouched records.
    json art = json{{"cover", g.cover}, {"back", g.back}, {"disc", legacy_disc},
                    {"gallery", g.gallery}, {"discs", discs}};
    return json{{"id", g.id},
                {"title", g.title},
                {"year", g.year},
                {"publisher", g.publisher},
                {"developer", g.developer},
                {"genre", g.genre},
                {"platform", g.platform},
                {"description", g.description},
                {"description_source", g.description_source},
                {"description_url", g.description_url},
                {"requirements", req},
                {"community_media_bootable", g.media_bootable},
                {"sound_blaster_irq", g.sb_irq},
                {"extra_args", g.extra_args},
                {"dumps", dumps},
                {"artwork", art},
                {"created", g.created},
                {"modified", g.modified}};
}

GameRecord game_from_json(const json& j) {
    GameRecord g;
    g.id = jstring(j, "id");
    g.title = jstring(j, "title");
    g.year = jint(j, "year");
    g.publisher = jstring(j, "publisher");
    g.developer = jstring(j, "developer");
    g.genre = jstring(j, "genre");
    g.platform = jstring(j, "platform");
    g.description = jstring(j, "description");
    g.description_source = jstring(j, "description_source");
    g.description_url = jstring(j, "description_url");
    const json req = j.contains("requirements") ? j["requirements"] : json::object();
    g.os = jstrings(req, "os");
    g.install_mb = jint(req, "install_mb");
    g.requires_hdd = jbool(req, "requires_hdd");
    g.media_bootable = jbool(j, "community_media_bootable");
    g.sb_irq = jint(j, "sound_blaster_irq");
    g.extra_args = jstrings(j, "extra_args");
    if (j.contains("dumps") && j["dumps"].is_array())
        for (const auto& d : j["dumps"]) g.dumps.push_back(dump_from_json(d));
    const json art = j.contains("artwork") ? j["artwork"] : json::object();
    g.cover = jstring(art, "cover");
    g.back = jstring(art, "back");
    g.disc = jstring(art, "disc");
    if (art.contains("discs") && art["discs"].is_array()) {
        for (const auto& d : art["discs"]) {
            if (!d.is_object()) continue;
            DiscArtwork disc_art;
            disc_art.label = jstring(d, "label");
            disc_art.path = jstring(d, "path");
            if (!disc_art.path.empty()) g.discs.push_back(std::move(disc_art));
        }
    }
    if (g.discs.empty() && !g.disc.empty()) g.discs.push_back({"", g.disc});
    if (!g.discs.empty()) g.disc = g.discs.front().path;
    g.gallery = jstrings(art, "gallery");
    g.created = jstring(j, "created");
    g.modified = jstring(j, "modified");
    return g;
}

bool write_text_atomic(const std::string& path, const std::string& text, std::string& error) {
    std::error_code ec;
    const fs::path p(path);
    if (p.has_parent_path()) fs::create_directories(p.parent_path(), ec);
    const std::string temp = path + ".tmp";
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        if (!out) {
            error = "cannot write " + temp;
            return false;
        }
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
        if (!out) {
            error = "cannot write " + temp;
            return false;
        }
    }
    fs::rename(temp, p, ec);
    if (ec) {
        fs::remove(p, ec);
        ec.clear();
        fs::rename(temp, p, ec);
    }
    if (ec) {
        error = "cannot replace " + path + ": " + ec.message();
        fs::remove(temp, ec);
        return false;
    }
    return true;
}

void append_u64(Sha256& hash, std::uint64_t value) {
    std::array<std::uint8_t, 8> bytes{};
    for (int i = 0; i < 8; ++i) bytes[i] = std::uint8_t(value >> (8 * i));
    hash.update(bytes.data(), bytes.size());
}

std::string encode_hex(const std::array<std::uint8_t, 32>& digest) { return Sha256::hex(digest); }

FILE* open_pipe(const std::string& command) {
#ifdef _WIN32
    return _popen(command.c_str(), "r");
#else
    return popen(command.c_str(), "r");
#endif
}
int close_pipe(FILE* pipe) {
#ifdef _WIN32
    return _pclose(pipe);
#else
    return pclose(pipe);
#endif
}

std::string sanitize_language(std::string lang) {
    lang = lower_ascii(lang);
    std::string out;
    for (char c : lang)
        if (c >= 'a' && c <= 'z') out.push_back(c);
    if (out.empty()) out = "en";
    return out;
}

bool http_get(const std::string& url, std::string& out, std::string& error) {
    const std::string command =
        "curl -sS -L --max-time 20 -A \"OldBoxLauncher/0.1\" \"" + url + "\"";
    FILE* pipe = open_pipe(command);
    if (!pipe) {
        error = "cannot start curl";
        return false;
    }
    char buffer[4096];
    while (std::size_t n = std::fread(buffer, 1, sizeof(buffer), pipe)) out.append(buffer, n);
    const int status = close_pipe(pipe);
    if (out.empty()) {
        error = "network request failed (curl exit " + std::to_string(status) + ")";
        return false;
    }
    if (status != 0) {
        error = "network request failed (curl exit " + std::to_string(status) + ")";
        return false;
    }
    return true;
}

} // namespace

std::string now_iso8601() {
    const std::time_t t = std::time(nullptr);
    std::tm tm{};
#ifdef _MSC_VER
    gmtime_s(&tm, &t);
#else
    gmtime_r(&t, &tm);
#endif
    char buffer[32];
    std::snprintf(buffer, sizeof(buffer), "%04d-%02d-%02dT%02d:%02d:%02dZ", tm.tm_year + 1900,
                  tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
    return buffer;
}

std::string slugify_id(const std::string& title) {
    static const char* const kCyrillic[32] = {
        "a", "b", "v", "g", "d", "e", "zh", "z", "i", "y", "k", "l", "m", "n", "o", "p",
        "r", "s", "t", "u", "f", "h", "ts", "ch", "sh", "sch", "", "y", "", "e", "yu", "ya"};
    std::string out;
    bool pending_dash = false;
    for (std::size_t i = 0; i < title.size();) {
        const unsigned char c = static_cast<unsigned char>(title[i]);
        std::string piece;
        if (c < 0x80) {
            if (std::isalnum(c)) piece = std::string(1, char(std::tolower(c)));
            ++i;
        } else {
            // Decode one UTF-8 code point, fold Cyrillic upper case to lower
            // case and transliterate the Russian alphabet.
            std::uint32_t cp = 0;
            std::size_t extra = 0;
            if ((c & 0xE0) == 0xC0) { cp = c & 0x1F; extra = 1; }
            else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; extra = 2; }
            else if ((c & 0xF8) == 0xF0) { cp = c & 0x07; extra = 3; }
            if (i + extra >= title.size()) { ++i; continue; }
            bool valid = true;
            for (std::size_t k = 1; k <= extra; ++k) {
                const unsigned char next = static_cast<unsigned char>(title[i + k]);
                if ((next & 0xC0) != 0x80) { valid = false; break; }
                cp = (cp << 6) | (next & 0x3F);
            }
            if (!valid) { ++i; continue; }
            i += extra + 1;
            if (cp >= 0x0410 && cp <= 0x042F) cp += 0x20;
            else if (cp == 0x0401) cp = 0x0451;
            if (cp >= 0x0430 && cp <= 0x044F) piece = kCyrillic[cp - 0x0430];
            else if (cp == 0x0451) piece = "e";
        }
        if (!piece.empty()) {
            if (pending_dash && !out.empty()) out.push_back('-');
            pending_dash = false;
            out += piece;
        } else if (!out.empty()) {
            pending_dash = true;
        }
        if (out.size() >= 60) break;
    }
    while (!out.empty() && out.back() == '-') out.pop_back();
    if (out.empty()) out = "game";
    // Keep slugs safe as file-system directory names.
    for (char& c : out)
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-')) c = '-';
    return out;
}

std::string make_unique_game_id(const Library& library, const std::string& title) {
    const std::string base = slugify_id(title);
    auto exists = [&](const std::string& id) {
        for (const GameRecord& g : library.games)
            if (lower_ascii(g.id) == lower_ascii(id)) return true;
        return false;
    };
    if (!exists(base)) return base;
    for (int i = 2; i < 10000; ++i) {
        const std::string id = base + "-" + std::to_string(i);
        if (!exists(id)) return id;
    }
    return base + "-" + std::to_string(std::time(nullptr));
}

std::vector<ScanViewItem> main_scan_items(const GameRecord& game, const std::string& disc_path) {
    std::vector<ScanViewItem> items;
    items.reserve(3);
    auto add = [&items](const std::string& path, const std::string& caption) {
        if (path.empty()) return;
        for (const ScanViewItem& item : items)
            if (item.path == path) return;
        items.push_back(ScanViewItem{path, caption});
    };
    add(game.cover, "Обложка");
    {
        std::string caption = "Диск";
        // The resolved path may point at any disc of a multi-disc set; label
        // it with the matching DiscArtwork when there is one.
        for (const DiscArtwork& disc : game.discs) {
            if (disc.path == disc_path && !disc.label.empty()) {
                caption += " · " + disc.label;
                break;
            }
        }
        add(disc_path, caption);
    }
    add(game.back, "Задняя обложка");
    return items;
}

bool load_library(const std::string& path, Library& out, std::string& error) {
    out = Library{};
    std::error_code ec;
    if (!fs::exists(path, ec)) return true;
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        error = "cannot open " + path;
        return false;
    }
    std::stringstream buffer;
    buffer << in.rdbuf();
    try {
        const json root = json::parse(buffer.str());
        out.schema = jint(root, "schema", 1);
        out.fingerprint_version = jstring(root, "fingerprint_version", "v1");
        out.updated = jstring(root, "updated");
        if (root.contains("games") && root["games"].is_array())
            for (const auto& g : root["games"]) out.games.push_back(game_from_json(g));
    } catch (const std::exception& e) {
        error = std::string("library JSON parse error: ") + e.what();
        return false;
    }
    return true;
}

bool save_library(const std::string& path, const Library& library, std::string& error) {
    try {
        json root;
        root["schema"] = library.schema;
        root["fingerprint_version"] = library.fingerprint_version;
        root["updated"] = library.updated.empty() ? now_iso8601() : library.updated;
        json games = json::array();
        for (const GameRecord& g : library.games) games.push_back(game_to_json(g));
        root["games"] = games;
        return write_text_atomic(path, root.dump(2) + "\n", error);
    } catch (const std::exception& e) {
        error = std::string("cannot serialise library: ") + e.what();
        return false;
    }
}

bool load_settings(const std::string& path, LauncherSettings& out) {
    out = LauncherSettings{};
    std::ifstream in(path, std::ios::binary);
    if (!in) return true;
    std::stringstream buffer;
    buffer << in.rdbuf();
    try {
        const json root = json::parse(buffer.str());
        out.dump_dirs = jstrings(root, "dump_dirs");
        out.last_game = jstring(root, "last_game");
        out.last_hdd = jstring(root, "last_hdd");
        out.last_floppy = jstring(root, "last_floppy");
        const std::string theme = jstring(root, "theme");
        if (!theme.empty()) out.theme = theme;
        out.cd_only = jbool(root, "cd_only", false);
        if (root.contains("tile_zoom") && root["tile_zoom"].is_number())
            out.tile_zoom = root["tile_zoom"].get<float>();
        out.scan_on_start = jbool(root, "scan_on_start", true);
        const std::string cpu = jstring(root, "cpu", "233");
        out.cpu = cpu == "333" ? "333" : "233";
        const int sched = jint(root, "sched_mhz", 48);
        out.sched_mhz = sched >= 4 && sched <= 1024 ? std::uint32_t(sched) : 48u;
        const int memory = jint(root, "memory_mb", 64);
        const bool valid_memory = memory >= 8 && memory <= 512 && (memory & (memory - 1)) == 0;
        out.memory_mb = valid_memory ? std::uint32_t(memory) : 64u;
        const std::string hud_key = jstring(root, "hud_key", kDefaultHudHotkey);
        const auto parsed_key = parse_hotkey(hud_key);
        const auto default_key = parse_hotkey(kDefaultHudHotkey);
        out.hud_key = parsed_key ? hotkey_name(*parsed_key)
                                 : (default_key ? hotkey_name(*default_key) : std::string("Ctrl+F1"));
        out.audio_enabled = jbool(root, "audio_enabled", true);
        out.voodoo_enabled = jbool(root, "voodoo_enabled", true);
        const int threads = jint(root, "voodoo_threads", 4);
        out.voodoo_threads = threads >= 1 && threads <= 8 ? unsigned(threads) : 4u;
        out.perf_counters = jbool(root, "perf_counters", true);
    } catch (...) {
        return false;
    }
    return true;
}

bool save_settings(const std::string& path, const LauncherSettings& settings) {
    // Alphabetical insertion order: settings.json has always been written
    // with sorted keys and user files must not churn.
    json root;
    root["audio_enabled"] = settings.audio_enabled;
    root["cd_only"] = settings.cd_only;
    root["cpu"] = settings.cpu;
    root["dump_dirs"] = settings.dump_dirs;
    root["hud_key"] = settings.hud_key;
    root["last_floppy"] = settings.last_floppy;
    root["last_game"] = settings.last_game;
    root["last_hdd"] = settings.last_hdd;
    root["memory_mb"] = settings.memory_mb;
    root["perf_counters"] = settings.perf_counters;
    root["scan_on_start"] = settings.scan_on_start;
    root["sched_mhz"] = settings.sched_mhz;
    root["theme"] = settings.theme;
    root["tile_zoom"] = settings.tile_zoom;
    root["voodoo_enabled"] = settings.voodoo_enabled;
    root["voodoo_threads"] = settings.voodoo_threads;
    std::string error;
    return write_text_atomic(path, root.dump(2) + "\n", error);
}

bool fingerprint_file(const std::string& path, FileFingerprint& out, std::string& error) {
    std::error_code ec;
    const std::uint64_t size = fs::file_size(path, ec);
    if (ec) {
        error = "cannot stat " + path;
        return false;
    }
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        error = "cannot open " + path;
        return false;
    }
    Sha256 hash;
    hash.update("oldbox-sample-v1", 16);
    append_u64(hash, size);
    std::vector<char> buffer(256 * 1024);
    auto consume = [&](std::uint64_t offset, std::uint64_t length) -> bool {
        in.clear();
        in.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
        if (!in) return false;
        std::uint64_t left = length;
        while (left > 0) {
            const std::size_t want = std::size_t(std::min<std::uint64_t>(left, buffer.size()));
            in.read(buffer.data(), static_cast<std::streamsize>(want));
            const std::streamsize got = in.gcount();
            if (got <= 0) return false;
            hash.update(buffer.data(), std::size_t(got));
            left -= std::uint64_t(got);
        }
        return true;
    };
    if (size <= kWholeFileLimit) {
        if (size > 0 && !consume(0, size)) {
            error = "read error: " + path;
            return false;
        }
    } else {
        const std::array<std::uint64_t, 5> offsets = {
            0, size / 4, size / 2, size * 3 / 4, size - kSampleWindow};
        for (std::uint64_t offset : offsets) {
            append_u64(hash, offset);
            if (!consume(offset, kSampleWindow)) {
                error = "read error: " + path;
                return false;
            }
        }
    }
    std::array<std::uint8_t, 32> digest = hash.finish();
    out.size = size;
    out.sample_sha256 = encode_hex(digest);
    return true;
}

std::string dump_fingerprint(const std::vector<FileFingerprint>& files) {
    std::vector<FileFingerprint> sorted = files;
    std::sort(sorted.begin(), sorted.end(), [](const FileFingerprint& a, const FileFingerprint& b) {
        if (a.size != b.size) return a.size < b.size;
        return a.sample_sha256 < b.sample_sha256;
    });
    Sha256 hash;
    hash.update("oldbox-dump-v1\n", 15);
    append_u64(hash, sorted.size());
    for (const FileFingerprint& f : sorted) {
        append_u64(hash, f.size);
        hash.update(f.sample_sha256);
        hash.update("\n", 1);
    }
    return "v1:" + encode_hex(hash.finish());
}

namespace {
bool make_dump_file(const std::string& path, const std::string& role, DumpFile& out,
                    FileFingerprint& fp, std::string& error) {
    out.role = role;
    out.name = fs::path(path).filename().string();
    if (!fingerprint_file(path, fp, error)) return false;
    out.size = fp.size;
    out.sample_sha256 = fp.sample_sha256;
    return true;
}

std::string stem_of(const std::string& path) { return fs::path(path).stem().string(); }
} // namespace

bool build_dump_from_paths(const std::vector<std::string>& paths, DumpFileSet& out, std::string& error) {
    out = DumpFileSet{};
    if (paths.empty()) {
        error = "no dump files selected";
        return false;
    }
    // A cue sheet brings its referenced binary/audio files with it.
    std::string cue_path;
    for (const std::string& p : paths)
        if (extension_lower(p) == ".cue") { cue_path = absolute_path(p); break; }
    if (cue_path.empty()) {
        for (const std::string& p : paths) {
            if (extension_lower(p) != ".bin") continue;
            const fs::path sibling = fs::path(p).replace_extension(".cue");
            std::error_code ec;
            if (fs::exists(sibling, ec)) { cue_path = absolute_path(sibling.string()); break; }
        }
    }
    if (!cue_path.empty()) {
        CueSheet cue;
        if (!parse_cue_sheet(cue_path, cue, error)) return false;
        std::vector<FileFingerprint> payload;
        DumpFileSet result;
        result.launch_path = cue_path;
        {
            DumpFile cue_file;
            FileFingerprint fp;
            if (!make_dump_file(cue_path, "cue", cue_file, fp, error)) return false;
            result.record.files.push_back(cue_file);
        }
        std::set<std::string> seen;
        for (const std::string& name : cue.files) {
            const std::string resolved = resolve_cue_file(cue_path, name);
            if (resolved.empty()) {
                error = "cue references a missing file: " + name;
                return false;
            }
            const std::string abs = absolute_path(resolved);
            if (!seen.insert(lower_ascii(abs)).second) continue;
            const std::string ext = extension_lower(abs);
            const std::string role = ext == ".wav" ? "wav" : (ext == ".bin" || ext == ".raw" ? "bin" : "data");
            DumpFile file;
            FileFingerprint fp;
            if (!make_dump_file(abs, role, file, fp, error)) return false;
            result.record.files.push_back(file);
            payload.push_back(fp);
            result.payload_paths.push_back(abs);
        }
        if (payload.empty()) {
            error = "cue sheet has no payload files: " + cue_path;
            return false;
        }
        result.record.media = "cd";
        result.record.format = "cue";
        result.record.label = stem_of(cue_path);
        result.record.fingerprint = dump_fingerprint(payload);
        result.record.bootable = inspect_cd_image(cue_path).bootable;
        out = std::move(result);
        return true;
    }

    // ISO images.
    std::string iso_path;
    std::string floppy_path;
    for (const std::string& p : paths) {
        const std::string ext = extension_lower(p);
        if (ext == ".iso" && iso_path.empty()) iso_path = absolute_path(p);
        else if (is_floppy_extension(p) && floppy_path.empty()) floppy_path = absolute_path(p);
    }
    if (!iso_path.empty()) {
        std::uint64_t iso_count = 0;
        for (const std::string& p : paths)
            if (extension_lower(p) == ".iso") ++iso_count;
        if (iso_count > 1) {
            error = "select one ISO per dump";
            return false;
        }
        DumpFileSet result;
        DumpFile file;
        FileFingerprint fp;
        if (!make_dump_file(iso_path, "iso", file, fp, error)) return false;
        result.record.files.push_back(file);
        result.payload_paths.push_back(iso_path);
        result.launch_path = iso_path;
        result.record.media = "cd";
        result.record.format = "iso";
        const DiskAsset cd = inspect_cd_image(iso_path);
        result.record.label = cd.volume_label.empty() ? stem_of(iso_path) : cd.volume_label;
        result.record.bootable = cd.bootable;
        result.record.fingerprint = dump_fingerprint({fp});
        out = std::move(result);
        return true;
    }
    if (!floppy_path.empty()) {
        std::uint64_t count = 0;
        for (const std::string& p : paths)
            if (is_floppy_extension(p)) ++count;
        if (count > 1) {
            error = "select one floppy image per dump";
            return false;
        }
        DumpFileSet result;
        DumpFile file;
        FileFingerprint fp;
        if (!make_dump_file(floppy_path, "floppy", file, fp, error)) return false;
        result.record.files.push_back(file);
        result.payload_paths.push_back(floppy_path);
        result.launch_path = floppy_path;
        result.record.media = "floppy";
        result.record.format = "floppy";
        result.record.label = stem_of(floppy_path);
        const DiskAsset disk = inspect_disk_image(floppy_path, DiskAsset::Kind::Floppy);
        result.record.bootable = disk.bootable;
        result.record.fingerprint = dump_fingerprint({fp});
        out = std::move(result);
        return true;
    }
    error = "unsupported dump selection (need ISO, CUE/BIN or a floppy image)";
    return false;
}

std::vector<DumpFileSet> build_dumps_from_paths(const std::vector<std::string>& paths, std::string& error) {
    std::vector<DumpFileSet> out;
    std::set<std::string> cues;
    std::vector<std::string> isos;
    std::vector<std::string> floppies;
    std::string local_error;
    auto add_cue = [&](const std::string& path) {
        const std::string abs = absolute_path(path);
        if (cues.insert(abs).second) {}
    };
    for (const std::string& raw : paths) {
        const std::string p = absolute_path(raw);
        const std::string ext = extension_lower(p);
        if (ext == ".cue") add_cue(p);
        else if (ext == ".iso") isos.push_back(p);
        else if (ext == ".bin") {
            const fs::path sibling = fs::path(p).replace_extension(".cue");
            std::error_code ec;
            if (fs::exists(sibling, ec)) add_cue(sibling.string());
            else if (local_error.empty()) local_error = "BIN without a CUE sheet: " + p;
        } else if (ext == ".wav") {
            // Referenced by a cue; nothing standalone.
        } else if (is_floppy_extension(p)) {
            floppies.push_back(p);
        } else if (!ext.empty()) {
            if (local_error.empty()) local_error = "unsupported file type: " + p;
        }
    }
    // Cue sheets first: they own their BIN/WAV payloads.
    std::vector<std::string> cue_list(cues.begin(), cues.end());
    std::sort(cue_list.begin(), cue_list.end());
    for (const std::string& cue : cue_list) {
        DumpFileSet set;
        std::string cue_error;
        if (build_dump_from_paths({cue}, set, cue_error)) out.push_back(std::move(set));
        else if (local_error.empty()) local_error = cue_error;
    }
    for (const std::string& iso : isos) {
        DumpFileSet set;
        std::string iso_error;
        if (build_dump_from_paths({iso}, set, iso_error)) out.push_back(std::move(set));
        else if (local_error.empty()) local_error = iso_error;
    }
    for (const std::string& floppy : floppies) {
        std::error_code ec;
        if (fs::file_size(floppy, ec) > 4ull * 1024 * 1024 || ec) continue;
        DumpFileSet set;
        std::string floppy_error;
        if (build_dump_from_paths({floppy}, set, floppy_error)) out.push_back(std::move(set));
        else if (local_error.empty()) local_error = floppy_error;
    }
    // Deduplicate (a cue and its BIN selected together must yield one dump).
    std::set<std::string> fingerprints;
    std::vector<DumpFileSet> unique;
    for (DumpFileSet& set : out) {
        if (fingerprints.insert(set.record.fingerprint).second) unique.push_back(std::move(set));
    }
    error = local_error;
    return unique;
}

bool scan_dump_folder(const std::string& folder, DumpScanResult& out, std::string& error,
                      const std::function<void(const std::string&)>& progress) {
    out = DumpScanResult{};
    std::error_code ec;
    if (!fs::exists(folder, ec) || !fs::is_directory(folder, ec)) {
        error = "dump folder does not exist: " + folder;
        return false;
    }
    std::vector<std::string> files;
    fs::recursive_directory_iterator it(folder, fs::directory_options::skip_permission_denied, ec);
    if (ec) {
        error = "cannot scan " + folder + ": " + ec.message();
        return false;
    }
    for (const fs::recursive_directory_iterator end; it != end; it.increment(ec)) {
        if (ec) { ec.clear(); continue; }
        if (!it->is_regular_file(ec)) continue;
        out.files_seen++;
        const std::string ext = extension_lower(it->path().string());
        if (ext == ".cue" || ext == ".iso" || ext == ".img" || ext == ".ima" || ext == ".bin")
            files.push_back(it->path().string());
    }
    std::sort(files.begin(), files.end());
    std::set<std::string> consumed; // lowered absolute payload paths
    std::set<std::string> seen_fingerprints;
    std::vector<FoundDump> found;

    auto record_found = [&](DumpFileSet& set) {
        const bool payload_first = !set.payload_paths.empty();
        for (const std::string& p : set.payload_paths) consumed.insert(lower_ascii(p));
        if (set.record.fingerprint.empty() || !seen_fingerprints.insert(set.record.fingerprint).second)
            return;
        FoundDump dump;
        dump.fingerprint = set.record.fingerprint;
        dump.media = set.record.media;
        dump.format = set.record.format;
        dump.launch_path = set.launch_path;
        dump.payload_paths = set.payload_paths;
        for (const std::string& p : set.payload_paths) {
            std::error_code size_ec;
            const auto size = fs::file_size(p, size_ec);
            if (!size_ec) dump.bytes += size;
        }
        (void)payload_first;
        found.push_back(std::move(dump));
    };

    // Cue sheets before their BIN payloads so the BIN is not treated as a
    // separate raw image.
    for (const std::string& file : files) {
        if (progress) progress(file);
        if (extension_lower(file) != ".cue") continue;
        out.candidates++;
        DumpFileSet set;
        std::string cue_error;
        if (build_dump_from_paths({file}, set, cue_error)) record_found(set);
        else out.problems.push_back(cue_error);
    }
    for (const std::string& file : files) {
        const std::string ext = extension_lower(file);
        const std::string abs_lower = lower_ascii(absolute_path(file));
        if (ext == ".iso") {
            if (consumed.count(abs_lower)) continue;
            out.candidates++;
            DumpFileSet set;
            std::string iso_error;
            if (build_dump_from_paths({file}, set, iso_error)) record_found(set);
            else out.problems.push_back(iso_error);
        } else if (ext == ".img" || ext == ".ima") {
            if (consumed.count(abs_lower)) continue;
            std::error_code size_ec;
            const auto size = fs::file_size(file, size_ec);
            if (size_ec || size <= 0 || size > 4ull * 1024 * 1024) continue;
            out.candidates++;
            DumpFileSet set;
            std::string disk_error;
            if (build_dump_from_paths({file}, set, disk_error)) record_found(set);
        }
    }
    std::sort(found.begin(), found.end(), [](const FoundDump& a, const FoundDump& b) { return a.launch_path < b.launch_path; });
    out.dumps = std::move(found);
    error.clear();
    return true;
}

std::string url_encode(const std::string& text) {
    static constexpr char digits[] = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : text) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(char(c));
        } else {
            out.push_back('%');
            out.push_back(digits[c >> 4]);
            out.push_back(digits[c & 15]);
        }
    }
    return out;
}

bool fetch_wikipedia_summary(const std::string& title, const std::string& language,
                             std::string& out_extract, std::string& out_page_title,
                             std::string& out_url, std::string& error) {
    out_extract.clear();
    out_page_title.clear();
    out_url.clear();
    const std::string lang = sanitize_language(language);
    const std::string base = "https://" + lang + ".wikipedia.org";
    // 1. Search for the page title.
    const std::string search_url = base + "/w/api.php?action=query&list=search&format=json&srlimit=1&utf8=1&srsearch=" +
                                   url_encode(title);
    std::string body;
    if (!http_get(search_url, body, error)) return false;
    std::string page_title;
    try {
        const json result = json::parse(body);
        if (result.contains("query") && result["query"].contains("search") && result["query"]["search"].is_array() &&
            !result["query"]["search"].empty()) {
            page_title = result["query"]["search"][0].value("title", "");
        }
    } catch (const std::exception& e) {
        error = std::string("Wikipedia search parse error: ") + e.what();
        return false;
    }
    if (page_title.empty()) {
        error = "Wikipedia has no article for: " + title;
        return false;
    }
    // 2. Fetch its plain-text summary.
    std::string rest_title = page_title;
    for (char& c : rest_title)
        if (c == ' ') c = '_';
    const std::string summary_url = base + "/api/rest_v1/page/summary/" + url_encode(rest_title);
    body.clear();
    if (!http_get(summary_url, body, error)) return false;
    try {
        const json result = json::parse(body);
        out_extract = result.value("extract", "");
        if (out_extract.empty()) out_extract = result.value("description", "");
        out_page_title = result.value("title", page_title);
        if (result.contains("content_urls") && result["content_urls"].contains("desktop"))
            out_url = result["content_urls"]["desktop"].value("page", "");
    } catch (const std::exception& e) {
        error = std::string("Wikipedia summary parse error: ") + e.what();
        return false;
    }
    if (out_extract.empty()) {
        error = "Wikipedia article has no summary";
        return false;
    }
    return true;
}

} // namespace oldbox
