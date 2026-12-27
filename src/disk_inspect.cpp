#include "disk_inspect.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <set>
#include <string>
#include <system_error>
#include <vector>

namespace oldbox {
namespace {

namespace fs = std::filesystem;

std::string lower_ascii(std::string text) {
    for (char& c : text) c = char(std::tolower(static_cast<unsigned char>(c)));
    return text;
}

std::string trim_spaces(const std::string& text) {
    std::size_t b = 0, e = text.size();
    while (b < e && (text[b] == ' ' || text[b] == '\0')) ++b;
    while (e > b && (text[e - 1] == ' ' || text[e - 1] == '\0')) --e;
    return text.substr(b, e - b);
}

std::string clean_label(std::string label) {
    for (char& c : label) {
        const unsigned char u = static_cast<unsigned char>(c);
        if (u < 0x20 || u == 0x7F) c = ' ';
    }
    return trim_spaces(label);
}

std::uint16_t le16(const std::uint8_t* p) { return std::uint16_t(p[0] | (p[1] << 8)); }
std::uint32_t le32(const std::uint8_t* p) {
    return std::uint32_t(p[0]) | (std::uint32_t(p[1]) << 8) | (std::uint32_t(p[2]) << 16) | (std::uint32_t(p[3]) << 24);
}

struct FatEntry {
    std::string name;
    bool directory = false;
    std::uint32_t cluster = 0;
    std::uint32_t size = 0;
};

class FatVolume {
public:
    bool open(std::ifstream& file, std::uint64_t base, std::uint64_t size, std::string& error);
    [[nodiscard]] std::string type() const { return type_; }
    [[nodiscard]] std::string label() const { return label_; }
    [[nodiscard]] std::uint32_t bytes_per_sector() const { return bps_; }
    [[nodiscard]] std::uint32_t total_sectors() const { return total_sectors_; }
    [[nodiscard]] std::uint64_t total_bytes() const { return std::uint64_t(total_sectors_) * bps_; }
    [[nodiscard]] std::uint64_t free_bytes() const;
    [[nodiscard]] std::vector<FatEntry> list_root();
    [[nodiscard]] std::vector<FatEntry> list_dir(std::uint32_t cluster);

    [[nodiscard]] std::string os_name() const { return os_; }
    [[nodiscard]] std::string os_detail() const { return os_detail_; }
    [[nodiscard]] bool has_windows() const { return has_windows_; }
    [[nodiscard]] bool has_dos() const { return has_dos_; }
    [[nodiscard]] bool has_freedos() const { return has_freedos_; }
    [[nodiscard]] bool bootable() const { return bootable_; }
    [[nodiscard]] const std::vector<std::string>& root_names() const { return root_names_; }
    [[nodiscard]] std::string error() const { return error_; }

private:
    bool read_at(std::uint64_t offset, void* out, std::size_t len) const;
    std::optional<std::uint32_t> next_cluster(std::uint32_t cluster, std::uint32_t limit) const;
    std::vector<FatEntry> parse_dir(const std::vector<std::uint8_t>& data);
    void classify();

    std::ifstream* file_ = nullptr;
    std::uint64_t base_ = 0;
    std::uint64_t size_ = 0;
    std::uint32_t bps_ = 0;
    std::uint32_t spc_ = 0;
    std::uint32_t reserved_ = 0;
    std::uint32_t num_fats_ = 0;
    std::uint32_t root_entries_ = 0;
    std::uint32_t root_dir_sectors_ = 0;
    std::uint32_t fat_sectors_ = 0;
    std::uint32_t total_sectors_ = 0;
    std::uint32_t root_cluster_ = 0;
    std::uint32_t cluster_bytes_ = 0;
    std::uint32_t max_cluster_ = 0;
    std::uint64_t fat_offset_ = 0;
    std::uint64_t root_offset_ = 0;
    std::uint64_t data_offset_ = 0;
    std::string type_;
    std::string label_;
    std::string os_;
    std::string os_detail_;
    std::string error_;
    bool has_windows_ = false;
    bool has_dos_ = false;
    bool has_freedos_ = false;
    bool bootable_ = false;
    std::vector<std::string> root_names_;
    mutable std::vector<std::uint8_t> fat_cache_;
    mutable bool fat_cache_loaded_ = false;
};

bool FatVolume::read_at(std::uint64_t offset, void* out, std::size_t len) const {
    if (!file_) return false;
    file_->clear();
    file_->seekg(static_cast<std::streamoff>(offset), std::ios::beg);
    if (!*file_) return false;
    file_->read(static_cast<char*>(out), static_cast<std::streamsize>(len));
    return file_->gcount() == static_cast<std::streamsize>(len);
}

bool FatVolume::open(std::ifstream& file, std::uint64_t base, std::uint64_t size, std::string& error) {
    file_ = &file;
    base_ = base;
    size_ = size;
    std::uint8_t boot[512] = {};
    if (size < 512 || !read_at(base, boot, sizeof(boot))) {
        error = "cannot read boot sector";
        return false;
    }
    if (boot[510] != 0x55 || boot[511] != 0xAA) {
        error = "no 0x55AA boot signature";
        return false;
    }
    bps_ = le16(boot + 11);
    spc_ = boot[13];
    reserved_ = le16(boot + 14);
    num_fats_ = boot[16];
    root_entries_ = le16(boot + 17);
    const std::uint32_t total16 = le16(boot + 19);
    const std::uint32_t fat16 = le16(boot + 22);
    const std::uint32_t total32 = le32(boot + 32);
    const std::uint32_t fat32 = le32(boot + 36);
    if ((bps_ != 512 && bps_ != 1024 && bps_ != 2048 && bps_ != 4096) || spc_ == 0 || (spc_ & (spc_ - 1)) != 0 ||
        reserved_ == 0 || (num_fats_ != 1 && num_fats_ != 2)) {
        error = "not a FAT BPB";
        return false;
    }
    total_sectors_ = total16 != 0 ? total16 : total32;
    fat_sectors_ = fat16 != 0 ? fat16 : fat32;
    if (total_sectors_ == 0 || fat_sectors_ == 0) {
        error = "empty FAT BPB";
        return false;
    }
    root_dir_sectors_ = (root_entries_ * 32 + bps_ - 1) / bps_;
    const std::int64_t data_start = std::int64_t(reserved_) + std::int64_t(num_fats_) * fat_sectors_ + root_dir_sectors_;
    if (data_start >= total_sectors_) {
        error = "FAT data area is missing";
        return false;
    }
    const std::uint32_t cluster_count = (total_sectors_ - std::uint32_t(data_start)) / spc_;
    if (cluster_count == 0) {
        error = "FAT volume has no clusters";
        return false;
    }
    if (root_entries_ == 0 && fat16 == 0) type_ = "FAT32";
    else if (cluster_count < 4085) type_ = "FAT12";
    else if (cluster_count < 65525) type_ = "FAT16";
    else type_ = "FAT32";
    cluster_bytes_ = spc_ * bps_;
    max_cluster_ = cluster_count + 1;
    fat_offset_ = base_ + std::uint64_t(reserved_) * bps_;
    root_offset_ = fat_offset_ + std::uint64_t(num_fats_) * fat_sectors_ * bps_;
    data_offset_ = base_ + std::uint64_t(data_start) * bps_;
    root_cluster_ = type_ == "FAT32" ? le32(boot + 44) : 0;
    const std::size_t label_off = type_ == "FAT32" ? 71 : 43;
    label_ = clean_label(std::string(reinterpret_cast<const char*>(boot + label_off), 11));
    if (label_ == "NO NAME") label_.clear();
    bootable_ = (boot[0] == 0xEB || boot[0] == 0xE9);
    classify();
    if (!error_.empty()) {
        error = error_;
        return false;
    }
    return true;
}

std::optional<std::uint32_t> FatVolume::next_cluster(std::uint32_t cluster, std::uint32_t limit) const {
    if (cluster < 2 || cluster > max_cluster_) return std::nullopt;
    if (!fat_cache_loaded_) {
        const std::uint64_t fat_bytes = std::uint64_t(fat_sectors_) * bps_;
        if (fat_bytes > 128ull * 1024 * 1024) return std::nullopt;
        fat_cache_.resize(std::size_t(fat_bytes));
        if (!read_at(fat_offset_, fat_cache_.data(), fat_cache_.size())) return std::nullopt;
        fat_cache_loaded_ = true;
    }
    std::uint32_t value = 0;
    if (type_ == "FAT12") {
        const std::size_t off = cluster + cluster / 2;
        if (off + 1 >= fat_cache_.size()) return std::nullopt;
        value = std::uint32_t(fat_cache_[off] | (fat_cache_[off + 1] << 8));
        if (cluster & 1) value >>= 4;
        value &= 0x0FFF;
        if (value >= 0x0FF8) return std::nullopt;
    } else if (type_ == "FAT16") {
        const std::size_t off = std::size_t(cluster) * 2;
        if (off + 1 >= fat_cache_.size()) return std::nullopt;
        value = le16(fat_cache_.data() + off);
        if (value >= 0xFFF8) return std::nullopt;
    } else {
        const std::size_t off = std::size_t(cluster) * 4;
        if (off + 3 >= fat_cache_.size()) return std::nullopt;
        value = le32(fat_cache_.data() + off) & 0x0FFFFFFFu;
        if (value >= 0x0FFFFFF8u) return std::nullopt;
    }
    if (value < 2 || value > max_cluster_ || value == cluster) return std::nullopt;
    if (--limit == 0) return std::nullopt;
    return value;
}

std::uint64_t FatVolume::free_bytes() const {
    if (!file_) return 0;
    if (!fat_cache_loaded_) {
        const std::uint64_t fat_bytes = std::uint64_t(fat_sectors_) * bps_;
        if (fat_bytes > 128ull * 1024 * 1024) return 0;
        fat_cache_.resize(std::size_t(fat_bytes));
        if (!read_at(fat_offset_, fat_cache_.data(), fat_cache_.size())) return 0;
        fat_cache_loaded_ = true;
    }
    std::uint64_t free_clusters = 0;
    for (std::uint32_t c = 2; c <= max_cluster_; ++c) {
        std::uint32_t value = 0;
        if (type_ == "FAT12") {
            const std::size_t off = c + c / 2;
            if (off + 1 >= fat_cache_.size()) break;
            value = std::uint32_t(fat_cache_[off] | (fat_cache_[off + 1] << 8));
            if (c & 1) value >>= 4;
            value &= 0x0FFF;
        } else if (type_ == "FAT16") {
            const std::size_t off = std::size_t(c) * 2;
            if (off + 1 >= fat_cache_.size()) break;
            value = le16(fat_cache_.data() + off);
        } else {
            const std::size_t off = std::size_t(c) * 4;
            if (off + 3 >= fat_cache_.size()) break;
            value = le32(fat_cache_.data() + off) & 0x0FFFFFFFu;
        }
        if (value == 0) ++free_clusters;
    }
    return free_clusters * cluster_bytes_;
}

std::vector<FatEntry> FatVolume::parse_dir(const std::vector<std::uint8_t>& data) {
    std::vector<FatEntry> entries;
    for (std::size_t off = 0; off + 32 <= data.size(); off += 32) {
        const std::uint8_t* e = data.data() + off;
        if (e[0] == 0x00) break;
        if (e[0] == 0xE5) continue;
        const std::uint8_t attr = e[11];
        if ((attr & 0x3F) == 0x0F) continue; // LFN entry
        if (attr & 0x08) {
            const std::string vol = clean_label(std::string(reinterpret_cast<const char*>(e), 11));
            if (!vol.empty()) label_ = vol;
            continue;
        }
        std::string name(reinterpret_cast<const char*>(e), 8);
        std::string ext(reinterpret_cast<const char*>(e + 8), 3);
        name = trim_spaces(name);
        ext = trim_spaces(ext);
        if (name.empty() || name == "." || name == "..") continue;
        for (char& c : name) c = char(std::toupper(static_cast<unsigned char>(c)));
        for (char& c : ext) c = char(std::toupper(static_cast<unsigned char>(c)));
        if (!ext.empty()) name += "." + ext;
        FatEntry entry;
        entry.name = name;
        entry.directory = (attr & 0x10) != 0;
        const std::uint32_t lo = le16(e + 26);
        const std::uint32_t hi = type_ == "FAT32" ? le16(e + 20) : 0;
        entry.cluster = (hi << 16) | lo;
        entry.size = le32(e + 28);
        entries.push_back(std::move(entry));
    }
    return entries;
}

std::vector<FatEntry> FatVolume::list_root() {
    if (type_ != "FAT32") {
        const std::size_t bytes = std::size_t(root_dir_sectors_) * bps_;
        std::vector<std::uint8_t> data(bytes);
        if (!read_at(root_offset_, data.data(), data.size())) return {};
        return parse_dir(data);
    }
    return list_dir(root_cluster_);
}

std::vector<FatEntry> FatVolume::list_dir(std::uint32_t cluster) {
    std::vector<std::uint8_t> data;
    std::uint32_t current = cluster;
    std::uint32_t guard = 0;
    while (current >= 2 && guard++ < 65536) {
        if (data.size() > 32ull * 1024 * 1024) break;
        const std::size_t old = data.size();
        data.resize(old + cluster_bytes_);
        if (!read_at(data_offset_ + std::uint64_t(current - 2) * cluster_bytes_, data.data() + old, cluster_bytes_)) {
            data.resize(old);
            break;
        }
        const auto next = next_cluster(current, 65536);
        if (!next) break;
        current = *next;
    }
    return parse_dir(data);
}

void FatVolume::classify() {
    std::vector<FatEntry> root = list_root();
    root_names_.clear();
    bool has_io = false, has_command = false, has_kernel = false;
    for (const FatEntry& e : root) {
        root_names_.push_back(e.name);
        if (e.name == "IO.SYS") has_io = true;
        if (e.name == "COMMAND.COM") has_command = true;
        if (e.name == "KERNEL.SYS" || e.name == "FREEDOS") has_kernel = true;
    }
    has_freedos_ = has_kernel;
    has_dos_ = (has_io && has_command) || has_freedos_;
    for (const FatEntry& e : root) {
        if (e.name == "WINDOWS" && e.directory) {
            for (const FatEntry& w : list_dir(e.cluster)) {
                if (w.name == "SYSTEM.INI") { has_windows_ = true; os_detail_ = "WINDOWS\\SYSTEM.INI"; }
                else if (w.name == "SYSTEM.DAT" && os_detail_.empty()) { has_windows_ = true; os_detail_ = "WINDOWS\\SYSTEM.DAT"; }
                else if (w.name == "WIN.COM" && os_detail_.empty()) { has_windows_ = true; os_detail_ = "WINDOWS\\WIN.COM"; }
                else if (w.name == "SYSTEM.REG" && os_detail_.empty()) { has_windows_ = true; os_detail_ = "WINDOWS\\SYSTEM.REG"; }
            }
            if (has_windows_) break;
        }
    }
    // A bare WINDOWS directory is not enough, but Win 9x always has one of
    // the registry/ini files above; some stripped images only keep WIN.COM in
    // the root.
    if (!has_windows_) {
        for (const FatEntry& e : root) {
            if (e.name == "WIN.COM" && !e.directory) { has_windows_ = true; os_detail_ = "WIN.COM"; break; }
        }
    }
    if (has_windows_) os_ = "Windows 9x";
    else if (has_freedos_) os_ = "FreeDOS";
    else if (has_dos_) os_ = "MS-DOS";
    else if (!root.empty()) os_ = "Data disk";
    else os_ = "Empty";
}

std::string trim_path_for_display(const std::string& path) { return fs::path(path).filename().string(); }

// Tokenise the remainder of a CUE line, honouring quoted file names.
std::string cue_token(const std::string& text, std::size_t& pos) {
    while (pos < text.size() && (text[pos] == ' ' || text[pos] == '\t')) ++pos;
    if (pos >= text.size()) return {};
    if (text[pos] == '"') {
        const std::size_t end = text.find('"', pos + 1);
        if (end == std::string::npos) {
            std::string out = text.substr(pos + 1);
            pos = text.size();
            return out;
        }
        std::string out = text.substr(pos + 1, end - pos - 1);
        pos = end + 1;
        return out;
    }
    const std::size_t start = pos;
    while (pos < text.size() && text[pos] != ' ' && text[pos] != '\t') ++pos;
    return text.substr(start, pos - start);
}

bool inspect_iso_at(std::ifstream& file, std::uint64_t base, std::uint64_t size, DiskAsset& asset,
                    std::uint32_t sector_size = 2048, std::uint32_t user_offset = 0) {
    auto offset_of = [&](int sector) {
        return base + std::uint64_t(sector) * sector_size + user_offset;
    };
    for (int sector = 16; sector < 16 + 32; ++sector) {
        if (offset_of(sector) + 2048 > size) break;
        std::uint8_t vd[2048] = {};
        file.clear();
        file.seekg(static_cast<std::streamoff>(offset_of(sector)), std::ios::beg);
        if (!file.read(reinterpret_cast<char*>(vd), sizeof(vd))) break;
        if (std::memcmp(vd + 1, "CD001", 5) != 0) break;
        const std::uint8_t type = vd[0];
        if (type == 0) {
            if (std::memcmp(vd + 7, "EL TORITO SPECIFICATION", 22) == 0) asset.el_torito = true;
        } else if (type == 1) {
            asset.recognized = true;
            asset.filesystem = "ISO9660";
            std::string label(reinterpret_cast<const char*>(vd + 40), 32);
            while (!label.empty() && (label.back() == ' ' || label.back() == '\0')) label.pop_back();
            asset.volume_label = label;
            const std::uint32_t blocks = le32(vd + 80);
            asset.total_mb = std::uint64_t(blocks) * 2048 / (1024 * 1024);
            asset.bootable = asset.el_torito;
            return true;
        } else if (type == 255) {
            break;
        }
    }
    return false;
}

std::string find_case_insensitive(const fs::path& dir, const std::string& filename) {
    std::error_code ec;
    const fs::path direct = dir / filename;
    if (fs::exists(direct, ec)) return direct.string();
    const std::string wanted = lower_ascii(filename);
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        if (!entry.is_regular_file(ec)) continue;
        if (lower_ascii(entry.path().filename().string()) == wanted) return entry.path().string();
    }
    return {};
}

std::string file_extension_lower(const std::string& path) {
    std::string ext = fs::path(path).extension().string();
    for (char& c : ext) c = char(std::tolower(static_cast<unsigned char>(c)));
    return ext;
}

} // namespace

bool CueSheet::has_audio() const {
    for (const CueTrack& t : tracks)
        if (lower_ascii(t.type) == "audio") return true;
    return false;
}

std::string resolve_cue_file(const std::string& cue_path, const std::string& name) {
    std::error_code ec;
    const fs::path p(name);
    if (p.is_absolute()) return fs::exists(p, ec) ? p.string() : std::string();
    const fs::path dir = fs::path(cue_path).parent_path();
    return find_case_insensitive(dir.empty() ? fs::path(".") : dir, name);
}

bool parse_cue_sheet(const std::string& cue_path, CueSheet& out, std::string& error) {
    out = CueSheet{};
    std::ifstream in(cue_path);
    if (!in) {
        error = "cannot open cue sheet: " + cue_path;
        return false;
    }
    std::string line;
    std::string current_file;
    bool first = true;
    while (std::getline(in, line)) {
        if (first) {
            first = false;
            if (line.size() >= 3 && static_cast<unsigned char>(line[0]) == 0xEF &&
                static_cast<unsigned char>(line[1]) == 0xBB && static_cast<unsigned char>(line[2]) == 0xBF)
                line.erase(0, 3);
        }
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
        std::size_t pos = 0;
        while (pos < line.size() && (line[pos] == ' ' || line[pos] == '\t')) ++pos;
        const std::string keyword = [&] {
            const std::size_t start = pos;
            while (pos < line.size() && line[pos] != ' ' && line[pos] != '\t') ++pos;
            return lower_ascii(line.substr(start, pos - start));
        }();
        if (keyword == "file") {
            current_file = cue_token(line, pos);
            if (!current_file.empty()) out.files.push_back(current_file);
        } else if (keyword == "track") {
            const std::string number = cue_token(line, pos);
            const std::string type = cue_token(line, pos);
            CueTrack track;
            track.number = std::atoi(number.c_str());
            track.type = type;
            track.file = current_file;
            out.tracks.push_back(track);
        }
    }
    if (out.files.empty()) {
        error = "cue sheet has no FILE entries: " + cue_path;
        return false;
    }
    return true;
}

DiskAsset inspect_disk_image(const std::string& path, DiskAsset::Kind kind) {
    DiskAsset asset;
    asset.kind = kind;
    asset.path = path;
    asset.name = trim_path_for_display(path);
    std::error_code ec;
    asset.size_bytes = fs::file_size(path, ec);
    if (ec) {
        asset.error = "cannot stat image";
        return asset;
    }
    if (kind == DiskAsset::Kind::Cd) return inspect_cd_image(path);
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        asset.error = "cannot open image";
        return asset;
    }

    auto fill_from_volume = [&](const FatVolume& vol) {
        asset.recognized = true;
        asset.filesystem = vol.type();
        asset.volume_label = vol.label();
        asset.total_mb = vol.total_bytes() / (1024 * 1024);
        asset.free_mb = vol.free_bytes() / (1024 * 1024);
        asset.os = vol.os_name();
        asset.os_detail = vol.os_detail();
        asset.has_windows = vol.has_windows();
        asset.has_dos = vol.has_dos();
        asset.has_freedos = vol.has_freedos();
        // A formatted data disk also has a valid boot sector, but that does
        // not make it bootable.  Only volumes that actually carry an OS on
        // the boot path count (raw boot images are handled separately below).
        asset.bootable = vol.has_dos() || vol.has_freedos() || vol.has_windows();
        asset.root_entries = vol.root_names();
    };

    auto try_volume = [&](std::uint64_t base, FatVolume& vol) -> bool {
        std::string error;
        if (base >= asset.size_bytes) return false;
        if (!vol.open(file, base, asset.size_bytes - base, error)) {
            asset.error = error;
            return false;
        }
        return true;
    };

    if (kind == DiskAsset::Kind::Hdd) {
        std::uint8_t mbr[512] = {};
        file.read(reinterpret_cast<char*>(mbr), sizeof(mbr));
        if (mbr[510] == 0x55 && mbr[511] == 0xAA) {
            for (int i = 0; i < 4; ++i) {
                const std::uint8_t* e = mbr + 446 + i * 16;
                const std::uint8_t type = e[4];
                const std::uint32_t start = le32(e + 8);
                const std::uint32_t sectors = le32(e + 12);
                if (type == 0 || start == 0 || sectors == 0) continue;
                if (start > asset.size_bytes / 512) continue;
                FatVolume vol;
                if (try_volume(std::uint64_t(start) * 512, vol)) {
                    fill_from_volume(vol);
                    asset.error.clear();
                    return asset;
                }
            }
        }
        // Some test images are a bare FAT filesystem without an MBR, and an
        // MBR whose partition entries are unusable can still hold a valid
        // superfloppy layout.  Always fall back to sector 0.
        FatVolume vol;
        if (try_volume(0, vol)) {
            fill_from_volume(vol);
            asset.error.clear();
            return asset;
        }
        return asset;
    }

    // Floppy (or a raw whole-disk FAT image).
    FatVolume vol;
    if (try_volume(0, vol)) {
        fill_from_volume(vol);
        asset.error.clear();
        return asset;
    }
    std::uint8_t boot[512] = {};
    file.clear();
    file.seekg(0);
    if (file.read(reinterpret_cast<char*>(boot), sizeof(boot))) {
        asset.bootable = boot[510] == 0x55 && boot[511] == 0xAA && (boot[0] == 0xEB || boot[0] == 0xE9);
        if (asset.bootable) asset.os = "Bootable raw image";
    }
    return asset;
}

bool create_blank_hdd(const std::string& path, std::uint64_t bytes, std::string& error) {
    if (bytes < 512) {
        error = "image must be at least one sector";
        return false;
    }
    if (bytes % 512 != 0) {
        error = "image size must be a multiple of 512 bytes";
        return false;
    }
    const fs::path file_path(path);
    if (file_path.has_parent_path()) {
        std::error_code ec;
        fs::create_directories(file_path.parent_path(), ec); // ok when it already exists
    }
    std::FILE* file = std::fopen(path.c_str(), "wb");
    if (!file) {
        error = "cannot open '" + path + "' for writing";
        return false;
    }
    // Seek one byte short of the target size and write a single zero: the
    // rest of the file becomes implicit zeros (sparse on NTFS/ext4), the
    // same truncate tools/make_hdd.py performs.  Plain fseek is limited to
    // a 32-bit long on some hosts, hence the 64-bit variants below.
    bool ok;
#ifdef _WIN32
    ok = _fseeki64(file, static_cast<__int64>(bytes - 1), SEEK_SET) == 0;
#else
    ok = fseeko(file, static_cast<off_t>(bytes - 1), SEEK_SET) == 0;
#endif
    if (ok && std::fputc(0, file) == EOF) ok = false;
    if (std::fclose(file) != 0) ok = false;
    if (!ok) {
        error = "cannot write '" + path + "'";
        std::remove(path.c_str());
        return false;
    }
    std::error_code ec;
    const std::uintmax_t written = fs::file_size(file_path, ec);
    if (ec || written != bytes) {
        error = "short write on '" + path + "'";
        std::remove(path.c_str());
        return false;
    }
    return true;
}

DiskAsset inspect_cd_image(const std::string& path) {
    DiskAsset asset;
    asset.kind = DiskAsset::Kind::Cd;
    asset.path = path;
    asset.name = trim_path_for_display(path);
    std::error_code ec;
    asset.size_bytes = fs::file_size(path, ec);
    const std::string ext = file_extension_lower(path);
    if (ext == ".cue") {
        CueSheet cue;
        std::string error;
        if (!parse_cue_sheet(path, cue, error)) {
            asset.error = error;
            return asset;
        }
        asset.tracks = int(cue.tracks.size());
        asset.has_cdda = cue.has_audio();
        for (const CueTrack& t : cue.tracks) {
            const std::string lt = lower_ascii(t.type);
            if (lt == "audio") continue;
            const std::string data_path = resolve_cue_file(path, t.file);
            if (data_path.empty()) continue;
            const std::string dext = file_extension_lower(data_path);
            if (dext == ".iso" || lt.find("2048") != std::string::npos) {
                std::ifstream file(data_path, std::ios::binary);
                if (!file) continue;
                std::uint64_t fsize = fs::file_size(data_path, ec);
                if (inspect_iso_at(file, 0, fsize, asset)) break;
            } else if (dext == ".bin" && lt.find("2352") != std::string::npos) {
                // Raw bin: the volume descriptor is at sector 16 of the
                // track; user data starts at +16 (Mode 1) or +24 (Mode 2).
                std::ifstream file(data_path, std::ios::binary);
                if (!file) continue;
                std::uint64_t fsize = fs::file_size(data_path, ec);
                const std::uint32_t user_offset = lt.find("mode2") != std::string::npos ? 24u : 16u;
                if (inspect_iso_at(file, 0, fsize, asset, 2352, user_offset)) break;
            }
        }
        if (asset.recognized) asset.filesystem = "ISO9660";
        asset.bootable = asset.el_torito;
        return asset;
    }
    if (ext == ".bin") {
        // Try a sibling cue sheet first.
        fs::path sibling = fs::path(path);
        sibling.replace_extension(".cue");
        if (fs::exists(sibling, ec)) return inspect_cd_image(sibling.string());
        asset.error = "raw BIN needs a CUE sheet";
        return asset;
    }
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        asset.error = "cannot open image";
        return asset;
    }
    asset.tracks = 1;
    if (inspect_iso_at(file, 0, asset.size_bytes, asset)) {
        asset.filesystem = "ISO9660";
        asset.bootable = asset.el_torito;
    } else {
        asset.error = "no ISO9660 volume descriptor";
    }
    return asset;
}

namespace {
template <typename Fn>
void for_each_asset_file(const std::string& dir, Fn&& fn) {
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        if (ec) break;
        if (!entry.is_regular_file(ec)) continue;
        fn(entry.path());
    }
}
} // namespace

std::vector<DiskAsset> discover_hdd_assets(const std::string& assets_dir) {
    std::vector<DiskAsset> out;
    for_each_asset_file(assets_dir + "/hdd", [&](const fs::path& p) {
        const std::string ext = file_extension_lower(p.string());
        if (ext != ".img" && ext != ".raw") return;
        out.push_back(inspect_disk_image(p.string(), DiskAsset::Kind::Hdd));
    });
    std::sort(out.begin(), out.end(), [](const DiskAsset& a, const DiskAsset& b) { return a.name < b.name; });
    return out;
}

std::vector<DiskAsset> discover_floppy_assets(const std::string& assets_dir) {
    std::vector<DiskAsset> out;
    for_each_asset_file(assets_dir + "/floppy", [&](const fs::path& p) {
        const std::string ext = file_extension_lower(p.string());
        if (ext != ".img" && ext != ".ima") return;
        out.push_back(inspect_disk_image(p.string(), DiskAsset::Kind::Floppy));
    });
    std::sort(out.begin(), out.end(), [](const DiskAsset& a, const DiskAsset& b) { return a.name < b.name; });
    return out;
}

} // namespace oldbox
