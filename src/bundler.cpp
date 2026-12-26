// webemb-bundler: builds [runtime ELF][ROMFS][META] into one executable.
#include "format.hpp"

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace webemb;

static const char kFormatHpp[] =
#include "embedded_format.inc"
;
static const char kRuntimeCpp[] =
#include "embedded_runtime.inc"
;

// ---------- prompts ----------
static std::string ask(const std::string& label, const std::string& def = "") {
    for (;;) {
        std::cout << label;
        if (!def.empty()) std::cout << " [" << def << "]";
        std::cout << ": " << std::flush;
        std::string line;
        if (!std::getline(std::cin, line)) throw std::runtime_error("input closed");
        if (line.empty()) line = def;
        if (!line.empty()) return line;
    }
}

static std::uint32_t ask_uint(const std::string& label, std::uint32_t def, std::uint32_t lo, std::uint32_t hi) {
    for (;;) {
        std::string s = ask(label, std::to_string(def));
        try {
            unsigned long v = std::stoul(s);
            if (v >= lo && v <= hi) return static_cast<std::uint32_t>(v);
        } catch (...) {}
        std::cout << "  enter a number between " << lo << " and " << hi << "\n";
    }
}

static bool ask_bool(const std::string& label, bool def) {
    for (;;) {
        std::string s = ask(label + " (y/n)", def ? "y" : "n");
        if (s == "y" || s == "Y") return true;
        if (s == "n" || s == "N") return false;
    }
}

// ---------- helpers ----------
static std::vector<std::uint8_t> read_file(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    if (!f) throw std::runtime_error("cannot read " + p.string());
    f.seekg(0, std::ios::end);
    auto n = static_cast<std::size_t>(f.tellg());
    f.seekg(0);
    std::vector<std::uint8_t> v(n);
    if (n) f.read(reinterpret_cast<char*>(v.data()), static_cast<std::streamsize>(n));
    return v;
}

static void write_text(const fs::path& p, const char* s) {
    std::ofstream f(p, std::ios::binary);
    f << s;
    if (!f) throw std::runtime_error("cannot write " + p.string());
}

static std::size_t align_up(std::size_t v, std::size_t a) { return (v + a - 1) / a * a; }

// ---------- ROMFS (streamed: only header + paths + index live in memory) ----------
struct RomPlan {
    std::vector<std::uint8_t> head;  // RomHeader + path strings + index, up to the first file's data
    std::vector<std::pair<std::string, fs::path>> files;
    std::vector<RomEntry> ents;
    std::uint64_t total = 0;         // ROMFS size in bytes
};

static RomPlan plan_romfs(const fs::path& root, const fs::path& exclude) {
    RomPlan pl;
    fs::path base = root.lexically_normal();
    if (!base.has_filename()) base = base.parent_path();
    std::error_code ec;
    const bool have_exclude = fs::exists(exclude, ec);
    for (auto it = fs::recursive_directory_iterator(base, fs::directory_options::follow_directory_symlink);
         it != fs::recursive_directory_iterator(); ++it) {
        if (it.depth() > 64) throw std::runtime_error("directory nesting too deep (symlink loop?)");
        if (!it->is_regular_file()) continue;
        if (have_exclude && fs::equivalent(it->path(), exclude, ec)) continue;  // never embed the output itself
        pl.files.emplace_back(it->path().lexically_relative(base).generic_string(), it->path());
    }
    std::sort(pl.files.begin(), pl.files.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    if (pl.files.empty()) throw std::runtime_error("embed directory has no files");

    const std::size_t n = pl.files.size();
    pl.ents.resize(n);
    std::size_t pos = sizeof(RomHeader);
    for (std::size_t i = 0; i < n; ++i) {
        pl.ents[i].path_off = static_cast<std::uint32_t>(pos);
        pl.ents[i].path_len = static_cast<std::uint32_t>(pl.files[i].first.size());
        pos += pl.files[i].first.size();
    }
    pos = align_up(pos, 8);
    const std::size_t index_off = pos;
    pos += n * sizeof(RomEntry);
    pos = align_up(pos, 16);
    if (pos > UINT32_MAX) throw std::runtime_error("too many files");
    const std::size_t head_size = pos;
    for (std::size_t i = 0; i < n; ++i) {
        std::uint64_t sz = fs::file_size(pl.files[i].second);
        pl.ents[i].data_off = pos;
        pl.ents[i].size = sz;
        pos = align_up(pos + sz, 16);
    }
    pl.total = pos;

    pl.head.assign(head_size, 0);
    RomHeader h{};
    std::memcpy(h.magic, "WEBROMFS", 8);
    h.version = 1;
    h.count = static_cast<std::uint32_t>(n);
    h.index_off = index_off;
    h.total_size = pl.total;
    std::memcpy(pl.head.data(), &h, sizeof h);
    for (std::size_t i = 0; i < n; ++i) {
        std::memcpy(pl.head.data() + pl.ents[i].path_off, pl.files[i].first.data(), pl.files[i].first.size());
        std::memcpy(pl.head.data() + index_off + i * sizeof(RomEntry), &pl.ents[i], sizeof(RomEntry));
    }
    return pl;
}

static void copy_bytes(std::istream& in, std::ostream& out, std::uint64_t n) {
    static std::vector<char> buf(1 << 20);
    while (n) {
        std::uint64_t k = std::min<std::uint64_t>(n, buf.size());
        in.read(buf.data(), static_cast<std::streamsize>(k));
        if (static_cast<std::uint64_t>(in.gcount()) != k) throw std::runtime_error("short read (file changed?)");
        out.write(buf.data(), static_cast<std::streamsize>(k));
        n -= k;
    }
}

static void write_zeros(std::ostream& out, std::uint64_t n) {
    static const char z[4096] = {};
    while (n) {
        std::uint64_t k = std::min<std::uint64_t>(n, sizeof z);
        out.write(z, static_cast<std::streamsize>(k));
        n -= k;
    }
}

static void write_romfs(std::ostream& out, const RomPlan& pl) {
    out.write(reinterpret_cast<const char*>(pl.head.data()), static_cast<std::streamsize>(pl.head.size()));
    std::uint64_t pos = pl.head.size();
    for (std::size_t i = 0; i < pl.files.size(); ++i) {
        const std::uint64_t off = pl.ents[i].data_off, sz = pl.ents[i].size;
        write_zeros(out, off - pos);
        std::ifstream f(pl.files[i].second, std::ios::binary);
        if (!f) throw std::runtime_error("cannot read " + pl.files[i].first);
        copy_bytes(f, out, sz);
        if (f.peek() != std::char_traits<char>::eof()) throw std::runtime_error("file changed while reading: " + pl.files[i].first);
        pos = off + sz;
    }
    write_zeros(out, pl.total - pos);
}

// ---------- runtime build ----------
struct TempDir {
    fs::path path;
    TempDir() {
        std::string t = (fs::temp_directory_path() / "webemb-XXXXXX").string();
        if (!mkdtemp(t.data())) throw std::runtime_error("mkdtemp failed");
        path = t;
    }
    ~TempDir() { std::error_code ec; fs::remove_all(path, ec); }
};

static fs::path build_runtime(const TempDir& tmp, bool static_libs) {
    if (std::system("pkg-config --exists gtk+-3.0 webkit2gtk-4.1") != 0)
        throw std::runtime_error("pkg-config cannot find gtk+-3.0 / webkit2gtk-4.1 (install the webkit2gtk-4.1 development package)");
    write_text(tmp.path / "format.hpp", kFormatHpp);
    write_text(tmp.path / "runtime.cpp", kRuntimeCpp);
    const char* env = std::getenv("CXX");
    std::string cxx = (env && *env) ? env : "g++";
    fs::path bin = tmp.path / "runtime";
    std::string cmd = cxx + " -std=c++20 -O3 -flto -DNDEBUG -ffunction-sections -fdata-sections"
                      " -Wl,--gc-sections,--as-needed" +
                      std::string(static_libs ? " -static-libstdc++ -static-libgcc" : "") +
                      " -s -o '" + bin.string() + "' '" +
                      (tmp.path / "runtime.cpp").string() + "' $(pkg-config --cflags --libs gtk+-3.0 webkit2gtk-4.1)";
    std::cout << "Compiling runtime (-O3 -flto)...\n" << std::flush;
    if (std::system(cmd.c_str()) != 0) throw std::runtime_error("runtime compilation failed");
    return bin;
}

// ---------- options: --config file and command-line flags ----------
static std::map<std::string, std::string> g_opts;  // config file first, then flags override
static bool g_no_prompt = false;

static const std::set<std::string> kKeys = {"title", "width", "height", "borderless", "resizable", "devtools",
                                            "author", "company", "version", "url", "svg", "embed", "output",
                                            "static_libs"};
static const std::set<std::string> kBoolKeys = {"borderless", "resizable", "devtools", "static_libs"};

static std::string trim(const std::string& s) {
    std::size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

static std::string norm_key(std::string k) {
    for (char& c : k) c = c == '-' ? '_' : static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return k;
}

static bool parse_bool(const std::string& v, const std::string& key) {
    std::string s;
    for (char c : v) s += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (s == "true" || s == "yes" || s == "y" || s == "1" || s == "on") return true;
    if (s == "false" || s == "no" || s == "n" || s == "0" || s == "off") return false;
    throw std::runtime_error("option '" + key + "': expected true or false, got '" + v + "'");
}

static void load_config(const fs::path& p) {
    std::ifstream f(p);
    if (!f) throw std::runtime_error("cannot read config " + p.string());
    std::string line;
    int ln = 0;
    while (std::getline(f, line)) {
        ++ln;
        line = trim(line);
        if (line.empty() || line[0] == '#' || line[0] == ';') continue;
        auto eq = line.find('=');
        if (eq == std::string::npos)
            throw std::runtime_error(p.string() + ":" + std::to_string(ln) + ": expected key = value");
        std::string key = norm_key(trim(line.substr(0, eq))), val = trim(line.substr(eq + 1));
        if (val.size() >= 2 && (val.front() == '"' || val.front() == '\'') && val.back() == val.front())
            val = val.substr(1, val.size() - 2);
        if (!kKeys.count(key))
            throw std::runtime_error(p.string() + ":" + std::to_string(ln) + ": unknown key '" + key + "'");
        g_opts[key] = val;
    }
}

static std::string opt_str(const std::string& key, const std::string& label, const std::string& def) {
    if (auto it = g_opts.find(key); it != g_opts.end()) return it->second;
    if (g_no_prompt) return def;
    return ask(label, def);
}

static std::uint32_t opt_uint(const std::string& key, const std::string& label, std::uint32_t def,
                              std::uint32_t lo, std::uint32_t hi) {
    if (auto it = g_opts.find(key); it != g_opts.end()) {
        unsigned long v = 0;
        const std::string& s = it->second;
        auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
        if (ec != std::errc{} || p != s.data() + s.size() || v < lo || v > hi)
            throw std::runtime_error("option '" + key + "': expected a number between " + std::to_string(lo) +
                                     " and " + std::to_string(hi));
        return static_cast<std::uint32_t>(v);
    }
    if (g_no_prompt) return def;
    return ask_uint(label, def, lo, hi);
}

static bool opt_bool(const std::string& key, const std::string& label, bool def) {
    if (auto it = g_opts.find(key); it != g_opts.end()) return parse_bool(it->second, key);
    if (g_no_prompt) return def;
    return ask_bool(label, def);
}

static void usage() {
    std::cout <<
        "Usage: webemb-bundler [--config FILE] [--no-prompt] [--key value ...]\n\n"
        "With no options every value is asked interactively. Values come from the config file\n"
        "first, then flags override it. Anything still missing is asked, unless --no-prompt is\n"
        "given (then defaults are used, and svg/embed are required).\n\n"
        "Keys (same names in the config file and as --flags; '-' and '_' are equivalent):\n"
        "  title (WebEmb App)  width (1024)  height (768)  borderless (false)  resizable (true)\n"
        "  devtools (false)    author  company  version (1.0.0)  url\n"
        "  svg (required)      embed (required, must contain index.html)   output (app)\n"
        "  static_libs (false) link libstdc++/libgcc statically into the runtime\n\n"
        "Config file: one 'key = value' per line, lines starting with # or ; are comments.\n"
        "Relative paths are relative to the current directory. Boolean flags may be written\n"
        "'--devtools' (true) or '--devtools false'.\n";
}

// ---------- main ----------
int main(int argc, char** argv) try {
    std::vector<std::pair<std::string, std::string>> cli;
    std::string config;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "-h" || a == "--help") { usage(); return 0; }
        if (a == "--no-prompt") { g_no_prompt = true; continue; }
        if (a.rfind("--", 0) != 0) throw std::runtime_error("unexpected argument: " + a);
        std::string key = a.substr(2), val;
        bool has_val = false;
        if (auto eq = key.find('='); eq != std::string::npos) { val = key.substr(eq + 1); key.resize(eq); has_val = true; }
        key = norm_key(key);
        if (key == "config") {
            if (!has_val) { if (i + 1 >= argc) throw std::runtime_error("--config needs a file"); val = argv[++i]; }
            config = val;
            continue;
        }
        if (!kKeys.count(key)) throw std::runtime_error("unknown option: --" + key);
        if (!has_val) {
            if (kBoolKeys.count(key) && (i + 1 >= argc || std::string(argv[i + 1]).rfind("--", 0) == 0)) val = "true";
            else {
                if (i + 1 >= argc) throw std::runtime_error("--" + key + " needs a value");
                val = argv[++i];
            }
        }
        cli.emplace_back(key, val);
    }
    if (!config.empty()) load_config(config);
    for (auto& [k, v] : cli) g_opts[k] = v;

    std::cout << "WebEmb bundler\n\n";

    std::string title   = opt_str("title", "Window title", "WebEmb App");
    std::uint32_t width  = opt_uint("width", "Window width", 1024, 100, 16384);
    std::uint32_t height = opt_uint("height", "Window height", 768, 100, 16384);
    bool borderless = opt_bool("borderless", "Borderless window", false);
    bool resizable  = opt_bool("resizable", "Resizable", true);
    bool devtools   = opt_bool("devtools", "Enable devtools", false);
    std::string author  = opt_str("author", "Author", "");
    std::string company = opt_str("company", "Company", "");
    std::string version = opt_str("version", "Version", "1.0.0");
    std::string url     = opt_str("url", "URL", "");
    bool static_libs = g_opts.count("static_libs") ? parse_bool(g_opts["static_libs"], "static_libs") : false;

    std::size_t used = title.size() + author.size() + company.size() + version.size() + url.size();
    if (used > META_PAYLOAD_MAX) throw std::runtime_error("metadata strings alone exceed the 64KB block");
    std::cout << "SVG budget: " << (META_PAYLOAD_MAX - used) << " bytes\n";

    std::vector<std::uint8_t> svg;
    auto load_svg = [&](const fs::path& p, std::string& err) {
        try {
            svg = read_file(p);
            if (used + svg.size() <= META_PAYLOAD_MAX) return true;
            err = "SVG is " + std::to_string(svg.size()) + " bytes, over budget by " +
                  std::to_string(used + svg.size() - META_PAYLOAD_MAX);
        } catch (const std::exception& e) { err = e.what(); }
        return false;
    };
    if (g_opts.count("svg") || g_no_prompt) {
        if (!g_opts.count("svg")) throw std::runtime_error("missing required option: svg");
        std::string err;
        if (!load_svg(g_opts["svg"], err)) throw std::runtime_error(err);
    } else {
        for (;;) {
            fs::path p = ask("SVG icon path");
            std::string err;
            if (load_svg(p, err)) break;
            std::cout << "  " << err << "\n";
        }
    }

    fs::path root;
    auto check_dir = [&](const fs::path& p, std::string& err) {
        if (!fs::is_directory(p)) { err = "not a directory"; return false; }
        if (!fs::is_regular_file(p / "index.html")) { err = "index.html not found in that directory"; return false; }
        return true;
    };
    if (g_opts.count("embed") || g_no_prompt) {
        if (!g_opts.count("embed")) throw std::runtime_error("missing required option: embed");
        root = g_opts["embed"];
        std::string err;
        if (!check_dir(root, err)) throw std::runtime_error("embed: " + err);
    } else {
        for (;;) {
            root = ask("Directory to embed (ROMFS)");
            std::string err;
            if (check_dir(root, err)) break;
            std::cout << "  " << err << "\n";
        }
    }
    fs::path out_path = opt_str("output", "Output file", "app");

    RomPlan plan = plan_romfs(root, out_path);
    std::cout << "ROMFS: " << plan.files.size() << " files, " << plan.total << " bytes\n";

    TempDir tmp;
    const fs::path runtime_bin = build_runtime(tmp, static_libs);
    const std::uint64_t elf_size = fs::file_size(runtime_bin);
    const std::uint64_t romfs_off = align_up(elf_size, 4096);

    std::vector<std::uint8_t> meta(META_SIZE, 0);
    MetaHeader h{};
    h.version = META_VERSION;
    h.flags = (borderless ? FLAG_BORDERLESS : 0u) | (resizable ? FLAG_RESIZABLE : 0u) | (devtools ? FLAG_DEVTOOLS : 0u);
    h.width = width;
    h.height = height;
    h.romfs_offset = romfs_off;
    h.romfs_size = plan.total;
    h.title_len = static_cast<std::uint32_t>(title.size());
    h.author_len = static_cast<std::uint32_t>(author.size());
    h.company_len = static_cast<std::uint32_t>(company.size());
    h.version_len = static_cast<std::uint32_t>(version.size());
    h.url_len = static_cast<std::uint32_t>(url.size());
    h.svg_len = static_cast<std::uint32_t>(svg.size());
    std::memcpy(meta.data(), &h, sizeof h);
    std::uint8_t* w = meta.data() + sizeof h;
    for (const std::string* s : {&title, &author, &company, &version, &url}) {
        std::memcpy(w, s->data(), s->size());
        w += s->size();
    }
    if (!svg.empty()) std::memcpy(w, svg.data(), svg.size());
    std::memcpy(meta.data() + META_SIZE - MAGIC_LEN, META_MAGIC, MAGIC_LEN);
    h.crc32 = meta_crc(meta.data());
    std::memcpy(meta.data() + CRC_OFFSET, &h.crc32, 4);

    {   // stream: runtime, pad, ROMFS (file by file), META
        std::ofstream f(out_path, std::ios::binary | std::ios::trunc);
        if (!f) throw std::runtime_error("cannot write " + out_path.string());
        {
            std::ifstream rt(runtime_bin, std::ios::binary);
            copy_bytes(rt, f, elf_size);
        }
        write_zeros(f, romfs_off - elf_size);
        write_romfs(f, plan);
        f.write(reinterpret_cast<const char*>(meta.data()), static_cast<std::streamsize>(meta.size()));
        f.flush();
        if (!f) throw std::runtime_error("write failed: " + out_path.string());
    }
    fs::permissions(out_path, fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec |
                              fs::perms::others_read | fs::perms::others_exec);
    std::cout << "Done: " << out_path << " (" << (romfs_off + plan.total + META_SIZE) << " bytes)\n";
    return 0;
} catch (const std::exception& e) {
    std::cerr << "error: " << e.what() << "\n";
    return 1;
}
