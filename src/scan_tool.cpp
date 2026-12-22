// Command-line front end for the scan preprocessor.  The launcher uses the same
// code in-process; this tool exists for batch conversion and diagnostics:
//
//   oldbox_scans disc  input.jpg output.png [--size N] [--angle DEG]
//   oldbox_scans cover input.jpg output.jpg [--size N] [--angle DEG]
//   oldbox_scans back  input.jpg output.jpg [--size N] [--angle DEG]
//   oldbox_scans detect input.jpg
//
// Without --angle the dominant text/edge orientation is detected.  --angle 0
// disables rotation.  Discs are written as RGBA PNGs with transparent pixels
// outside the reconstructed circle; covers are cropped to the rotated frame.
#include "scan_process.hpp"
#include "disk_inspect.hpp"
#include "game_library.hpp"

#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

using namespace oldbox;

namespace {
void usage() {
    std::fprintf(stderr,
                 "usage: oldbox_scans disc|cover|back <input> <output> [--size N] [--angle DEG]\n"
                 "       oldbox_scans detect <input>\n"
                 "       oldbox_scans inspect <disk-image|iso|cue>\n"
                 "       oldbox_scans scan <dumps-folder>\n"
                 "       oldbox_scans fingerprint <file>\n"
                 "       oldbox_scans dump <iso|cue|floppy-image>...\n");
}

bool parse_float(const char* text, float& out) {
    char* end = nullptr;
    out = std::strtof(text, &end);
    return end && *end == '\0';
}
} // namespace

int main(int argc, char** argv) {
    if (argc < 3) { usage(); return 2; }
    const std::string mode = argv[1];
    const std::string input = argv[2];

    if (mode == "inspect") {
        std::string ext = input;
        std::size_t dot = ext.find_last_of('.');
        if (dot != std::string::npos) {
            ext = ext.substr(dot);
            for (char& c : ext) c = char(std::tolower(static_cast<unsigned char>(c)));
        }
        DiskAsset asset;
        if (ext == ".iso" || ext == ".cue" || ext == ".bin") {
            asset = inspect_cd_image(input);
        } else {
            std::error_code ec;
            const auto size = std::filesystem::file_size(input, ec);
            const auto kind = (!ec && size <= 4ull * 1024 * 1024) ? DiskAsset::Kind::Floppy : DiskAsset::Kind::Hdd;
            asset = inspect_disk_image(input, kind);
        }
        std::printf("name=%s kind=%d recognized=%d fs=%s label=\"%s\" os=\"%s\" detail=\"%s\" "
                    "total_mb=%llu free_mb=%llu bootable=%d windows=%d dos=%d cdda=%d tracks=%d error=\"%s\"\n",
                    asset.name.c_str(), int(asset.kind), int(asset.recognized), asset.filesystem.c_str(),
                    asset.volume_label.c_str(), asset.os.c_str(), asset.os_detail.c_str(),
                    (unsigned long long)asset.total_mb, (unsigned long long)asset.free_mb, int(asset.bootable),
                    int(asset.has_windows), int(asset.has_dos), int(asset.has_cdda), asset.tracks,
                    asset.error.c_str());
        std::printf("root:");
        for (const std::string& name : asset.root_entries) std::printf(" %s", name.c_str());
        std::printf("\n");
        return 0;
    }
    if (mode == "scan") {
        DumpScanResult result;
        std::string scan_error;
        if (!scan_dump_folder(input, result, scan_error)) {
            std::fprintf(stderr, "oldbox_scans: %s\n", scan_error.c_str());
            return 1;
        }
        for (const FoundDump& d : result.dumps) {
            std::printf("%s %s %s launch=%s bytes=%llu\n", d.fingerprint.c_str(), d.media.c_str(),
                        d.format.c_str(), d.launch_path.c_str(), (unsigned long long)d.bytes);
        }
        for (const std::string& p : result.problems) std::fprintf(stderr, "problem: %s\n", p.c_str());
        return 0;
    }
    if (mode == "fingerprint") {
        FileFingerprint fp;
        std::string fp_error;
        if (!fingerprint_file(input, fp, fp_error)) {
            std::fprintf(stderr, "oldbox_scans: %s\n", fp_error.c_str());
            return 1;
        }
        std::printf("size=%llu sample=%s\n", (unsigned long long)fp.size, fp.sample_sha256.c_str());
        return 0;
    }
    if (mode == "dump") {
        std::vector<std::string> paths;
        for (int i = 2; i < argc; ++i) paths.push_back(argv[i]);
        std::string dump_error;
        std::vector<DumpFileSet> sets = build_dumps_from_paths(paths, dump_error);
        if (sets.empty()) {
            std::fprintf(stderr, "oldbox_scans: %s\n", dump_error.empty() ? "no dump built" : dump_error.c_str());
            return 1;
        }
        for (const DumpFileSet& set : sets) {
            std::printf("fingerprint=%s\nmedia=%s\nformat=%s\nlabel=%s\nbootable=%d\nlaunch=%s\n",
                        set.record.fingerprint.c_str(), set.record.media.c_str(), set.record.format.c_str(),
                        set.record.label.c_str(), int(set.record.bootable), set.launch_path.c_str());
            for (const DumpFile& file : set.record.files)
                std::printf("file=%s|%s|%llu|%s\n", file.role.c_str(), file.name.c_str(),
                            (unsigned long long)file.size, file.sample_sha256.c_str());
        }
        if (!dump_error.empty()) std::fprintf(stderr, "warning: %s\n", dump_error.c_str());
        return 0;
    }

    std::optional<Image> loaded = load_image_file(input);
    std::string error;
    if (!loaded) {
        std::fprintf(stderr, "oldbox_scans: %s\n", ("cannot load " + input).c_str());
        return 1;
    }
    if (mode == "detect") {
        const Image det = scale_to_fit(*loaded, 1000);
        DiscCircle c = detect_disc_circle(*loaded);
        std::printf("circle found=%d center=%.1f,%.1f radius=%.1f\n", int(c.found), c.center_x, c.center_y, c.radius);
        if (c.found) {
            const float angle = estimate_skew_angle(*loaded, c.center_x, c.center_y, c.radius, true);
            std::printf("disc skew correction=%.2f deg\n", angle);
            const DiscScanResult result = process_disc_scan(*loaded, 0.0f);
            std::printf("clipped=%d restored=%d\n", int(result.clipped), int(result.restored));
        }
        const float cover_angle = estimate_skew_angle(det, 0, 0, 0, false);
        std::printf("cover skew correction=%.2f deg\n", cover_angle);
        return 0;
    }
    if (argc < 4) { usage(); return 2; }
    const std::string output = argv[3];
    int max_size = 0;
    std::optional<float> angle;
    for (int i = 4; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--size" && i + 1 < argc) {
            max_size = std::atoi(argv[++i]);
        } else if (a == "--angle" && i + 1 < argc) {
            float v = 0;
            if (!parse_float(argv[++i], v)) { std::fprintf(stderr, "invalid angle\n"); return 2; }
            angle = v;
        } else {
            std::fprintf(stderr, "unknown option: %s\n", a.c_str());
            return 2;
        }
    }
    if (mode == "disc") {
        const DiscScanResult result = process_disc_scan(*loaded, angle);
        Image out = max_size > 0 ? scale_to_fit(result.image, max_size) : result.image;
        std::string save_error;
        if (!save_png_file(output, out, &save_error)) {
            std::fprintf(stderr, "oldbox_scans: %s\n", save_error.c_str());
            return 1;
        }
        std::printf("disc: center=%.1f,%.1f radius=%.1f angle=%.2f clipped=%d restored=%d out=%dx%d\n",
                    result.center_x, result.center_y, result.radius, result.angle_deg,
                    int(result.clipped), int(result.restored), out.width, out.height);
        return 0;
    }
    if (mode == "cover" || mode == "back") {
        const CoverScanResult result = process_cover_scan(*loaded, angle ? angle : std::optional<float>(std::nullopt));
        Image out = max_size > 0 ? scale_to_fit(result.image, max_size) : result.image;
        std::string save_error;
        bool ok = false;
        if (output.size() >= 4) {
            std::string ext = output.substr(output.size() - 4);
            for (char& ch : ext) ch = char(std::tolower(static_cast<unsigned char>(ch)));
            if (ext == ".jpg" || ext == "jpeg") {
                ok = save_jpeg_file(output, out, 90, &save_error);
            }
        }
        if (!ok) ok = save_png_file(output, out, &save_error);
        if (!ok) {
            std::fprintf(stderr, "oldbox_scans: %s\n", save_error.c_str());
            return 1;
        }
        std::printf("%s: angle=%.2f out=%dx%d\n", mode.c_str(), result.angle_deg, out.width, out.height);
        return 0;
    }
    usage();
    return 2;
}
