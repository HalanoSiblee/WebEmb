// webemb-fm: tiny GTK4 file browser that shows WebEmb META (icon + fields).
// Build: g++ -std=c++20 -O2 main.cpp -o webemb-fm $(pkg-config --cflags --libs gtk4)
// Run:   ./webemb-fm [directory]
// SVG icons are decoded by gdk-pixbuf, so the SVG loader (librsvg) must be installed.
//
// Detection is cheap: pread the last 12 bytes of each regular file, and only if they
// equal "HALANOSIBLEE" read the 64KB block. Everything between the META markers has
// no GTK dependency; copy it into a thumbnailer, a Qt/KDE plugin, a CLI tool, etc.
// sorry for using my name as magic at the moment we might change that later
#include <fcntl.h>
#include <gtk/gtk.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

namespace fs = std::filesystem;

// ---- META (no GTK) -------------------------------------------------------
namespace webemb {
constexpr std::size_t META_SIZE = 65536, MAGIC_LEN = 12;
constexpr char META_MAGIC[] = "HALANOSIBLEE";
constexpr std::uint32_t FLAG_BORDERLESS = 1, FLAG_RESIZABLE = 2, FLAG_DEVTOOLS = 4;

#pragma pack(push, 1)
struct MetaHeader {  // mirrors format.hpp
    std::uint32_t version, crc32, flags, width, height;
    std::uint64_t romfs_offset, romfs_size;
    std::uint32_t title_len, author_len, company_len, version_len, url_len, svg_len;
};
struct RomHeader {
    char magic[8];
    std::uint32_t version, count;
    std::uint64_t index_off, total_size;
};
#pragma pack(pop)

struct Meta {
    std::uint32_t flags = 0, width = 0, height = 0;
    std::uint64_t romfs_offset = 0, romfs_size = 0;
    std::int64_t files = -1;  // -1 = ROMFS header unreadable
    bool crc_ok = false;
    std::string title, author, company, version, url, svg;
};

inline std::uint32_t meta_crc(const std::uint8_t* b) {  // CRC32 skipping field at 4..8 and the magic
    std::uint32_t c = 0xFFFFFFFFu;
    for (std::size_t i = 0; i < META_SIZE - MAGIC_LEN; ++i) {
        std::uint8_t v = (i >= 4 && i < 8) ? 0 : b[i];
        c ^= v;
        for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
    }
    return ~c;
}

// Returns true if `path` (size `fsize`) carries a WebEmb META block.
inline bool read_meta(const std::string& path, std::uint64_t fsize, Meta& m) {
    if (fsize <= META_SIZE) return false;
    int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    bool ok = false;
    char magic[MAGIC_LEN];
    std::vector<std::uint8_t> blk(META_SIZE);
    if (pread(fd, magic, MAGIC_LEN, fsize - MAGIC_LEN) == (ssize_t)MAGIC_LEN &&
        std::memcmp(magic, META_MAGIC, MAGIC_LEN) == 0 &&
        pread(fd, blk.data(), META_SIZE, fsize - META_SIZE) == (ssize_t)META_SIZE) {
        MetaHeader h;
        std::memcpy(&h, blk.data(), sizeof h);
        std::uint64_t sum = std::uint64_t(h.title_len) + h.author_len + h.company_len + h.version_len + h.url_len + h.svg_len;
        if (h.version == 1 && sum <= META_SIZE - MAGIC_LEN - sizeof h) {
            m.crc_ok = meta_crc(blk.data()) == h.crc32;
            m.flags = h.flags; m.width = h.width; m.height = h.height;
            m.romfs_offset = h.romfs_offset; m.romfs_size = h.romfs_size;
            const char* p = reinterpret_cast<const char*>(blk.data() + sizeof h);
            for (auto [s, n] : {std::pair<std::string*, std::uint32_t>{&m.title, h.title_len}, {&m.author, h.author_len},
                                {&m.company, h.company_len}, {&m.version, h.version_len}, {&m.url, h.url_len}, {&m.svg, h.svg_len}}) {
                s->assign(p, n);
                p += n;
            }
            RomHeader rh;
            if (h.romfs_size >= sizeof rh && h.romfs_offset + h.romfs_size <= fsize - META_SIZE &&
                pread(fd, &rh, sizeof rh, h.romfs_offset) == (ssize_t)sizeof rh && std::memcmp(rh.magic, "WEBROMFS", 8) == 0)
                m.files = rh.count;
            ok = true;
        }
    }
    close(fd);
    return ok;
}
}  // namespace webemb
// ---- END META ------------------------------------------------------------

struct Entry {
    std::string name, path;
    bool is_dir = false, is_app = false;
    std::uint64_t size = 0;
    webemb::Meta meta;
};

struct Fm {
    GtkWidget *entry = nullptr, *list = nullptr, *icon = nullptr, *info = nullptr;
    std::string dir;
    std::vector<Entry> entries;
};

static GdkTexture* svg_texture(const std::string& svg, int px) {
    if (svg.empty()) return nullptr;
    GBytes* b = g_bytes_new(svg.data(), svg.size());
    GInputStream* s = g_memory_input_stream_new_from_bytes(b);
    g_bytes_unref(b);
    GError* err = nullptr;
    GdkPixbuf* pb = gdk_pixbuf_new_from_stream_at_scale(s, px, px, TRUE, nullptr, &err);
    g_object_unref(s);
    if (!pb) { g_clear_error(&err); return nullptr; }
    GdkTexture* t = gdk_texture_new_for_pixbuf(pb);
    g_object_unref(pb);
    return t;
}

static std::string human(std::uint64_t n) {
    const char* u[] = {"B", "KiB", "MiB", "GiB", "TiB"};
    double v = double(n);
    int i = 0;
    while (v >= 1024 && i < 4) { v /= 1024; ++i; }
    gchar* s = g_strdup_printf(i ? "%.1f %s" : "%.0f %s", v, u[i]);
    std::string r = s;
    g_free(s);
    return r;
}

static GtkWidget* make_row(const Entry& e) {
    GtkWidget* box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    gtk_widget_set_margin_start(box, 6);
    gtk_widget_set_margin_end(box, 6);
    gtk_widget_set_margin_top(box, 3);
    gtk_widget_set_margin_bottom(box, 3);

    GtkWidget* img = gtk_image_new();
    gtk_image_set_pixel_size(GTK_IMAGE(img), 40);
    if (e.is_app) {
        if (GdkTexture* t = svg_texture(e.meta.svg, 40)) {
            gtk_image_set_from_paintable(GTK_IMAGE(img), GDK_PAINTABLE(t));
            g_object_unref(t);
        } else gtk_image_set_from_icon_name(GTK_IMAGE(img), "application-x-executable");
    } else gtk_image_set_from_icon_name(GTK_IMAGE(img), e.is_dir ? "folder" : "text-x-generic");
    gtk_box_append(GTK_BOX(box), img);

    GtkWidget* lbl = gtk_label_new(nullptr);
    gtk_label_set_xalign(GTK_LABEL(lbl), 0);
    gchar* name = g_markup_escape_text(e.name.c_str(), -1);
    gchar* mk;
    if (e.is_app) {
        gchar* t = g_markup_escape_text(e.meta.title.c_str(), -1);
        gchar* v = g_markup_escape_text(e.meta.version.c_str(), -1);
        mk = g_strdup_printf("<b>%s</b> %s\n<small>%s</small>", t, v, name);
        g_free(t); g_free(v);
    } else mk = g_strdup_printf("%s", name);
    gtk_label_set_markup(GTK_LABEL(lbl), mk);
    g_free(name); g_free(mk);
    gtk_label_set_ellipsize(GTK_LABEL(lbl), PANGO_ELLIPSIZE_END);
    gtk_widget_set_hexpand(lbl, TRUE);
    gtk_box_append(GTK_BOX(box), lbl);
    return box;
}

static void rebuild(Fm* fm) {
    while (GtkWidget* c = gtk_widget_get_first_child(fm->list)) gtk_list_box_remove(GTK_LIST_BOX(fm->list), c);
    gtk_editable_set_text(GTK_EDITABLE(fm->entry), fm->dir.c_str());
    gtk_picture_set_paintable(GTK_PICTURE(fm->icon), nullptr);
    gtk_label_set_text(GTK_LABEL(fm->info), "");
    fm->entries.clear();

    std::error_code ec;
    for (const auto& de : fs::directory_iterator(fm->dir, fs::directory_options::skip_permission_denied, ec)) {
        Entry e;
        e.name = de.path().filename().string();
        if (e.name.empty() || e.name[0] == '.') continue;
        e.path = de.path().string();
        std::error_code ec2;
        e.is_dir = de.is_directory(ec2);
        if (!e.is_dir && de.is_regular_file(ec2)) {
            e.size = de.file_size(ec2);
            e.is_app = !ec2 && webemb::read_meta(e.path, e.size, e.meta);
        }
        fm->entries.push_back(std::move(e));
    }
    std::sort(fm->entries.begin(), fm->entries.end(), [](const Entry& a, const Entry& b) {
        if (a.is_dir != b.is_dir) return a.is_dir;
        return g_ascii_strcasecmp(a.name.c_str(), b.name.c_str()) < 0;
    });
    for (std::size_t i = 0; i < fm->entries.size(); ++i) {
        GtkWidget* row = gtk_list_box_row_new();
        gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(row), make_row(fm->entries[i]));
        g_object_set_data(G_OBJECT(row), "idx", GSIZE_TO_POINTER(i));
        gtk_list_box_append(GTK_LIST_BOX(fm->list), row);
    }
}

static void on_selected(GtkListBox*, GtkListBoxRow* row, gpointer user) {
    Fm* fm = static_cast<Fm*>(user);
    gtk_picture_set_paintable(GTK_PICTURE(fm->icon), nullptr);
    gtk_label_set_text(GTK_LABEL(fm->info), "");
    if (!row) return;
    const Entry& e = fm->entries[GPOINTER_TO_SIZE(g_object_get_data(G_OBJECT(row), "idx"))];

    std::string out;
    auto kv = [&](const char* k, const std::string& v) {
        gchar* s = g_markup_printf_escaped("<b>%s</b>  %s\n", k, v.c_str());
        out += s;
        g_free(s);
    };
    if (!e.is_app) {
        kv("Name", e.name);
        kv("Type", e.is_dir ? "Folder" : "File (no WebEmb META)");
        if (!e.is_dir) kv("Size", human(e.size));
    } else {
        const auto& m = e.meta;
        if (GdkTexture* t = svg_texture(m.svg, 128)) {
            gtk_picture_set_paintable(GTK_PICTURE(fm->icon), GDK_PAINTABLE(t));
            g_object_unref(t);
        }
        std::string flags;
        auto add = [&](bool on, const char* n) { if (on) flags += (flags.empty() ? "" : ", ") + std::string(n); };
        add(m.flags & webemb::FLAG_BORDERLESS, "borderless");
        add(m.flags & webemb::FLAG_RESIZABLE, "resizable");
        add(m.flags & webemb::FLAG_DEVTOOLS, "devtools");
        kv("Title", m.title);
        kv("Version", m.version);
        kv("Author", m.author);
        kv("Company", m.company);
        kv("URL", m.url);
        kv("Window", std::to_string(m.width) + " x " + std::to_string(m.height));
        kv("Flags", flags.empty() ? "none" : flags);
        kv("ROMFS", human(m.romfs_size) + (m.files >= 0 ? ", " + std::to_string(m.files) + " files" : ", header unreadable"));
        kv("File size", human(e.size));
        kv("SVG icon", std::to_string(m.svg.size()) + " bytes");
        kv("META checksum", m.crc_ok ? "OK" : "MISMATCH");
    }
    gtk_label_set_markup(GTK_LABEL(fm->info), out.c_str());
}

static void go(Fm* fm, const std::string& d) {
    std::error_code ec;
    fs::path p = fs::canonical(d, ec);
    if (ec || !fs::is_directory(p, ec)) return;
    fm->dir = p.string();
    rebuild(fm);
}

static void on_activated(GtkListBox*, GtkListBoxRow* row, gpointer user) {
    Fm* fm = static_cast<Fm*>(user);
    const Entry& e = fm->entries[GPOINTER_TO_SIZE(g_object_get_data(G_OBJECT(row), "idx"))];
    if (e.is_dir) { std::string p = e.path; go(fm, p); }
}
static void on_up(GtkButton*, gpointer user) {
    Fm* fm = static_cast<Fm*>(user);
    go(fm, fs::path(fm->dir).parent_path().string());
}
static void on_entry(GtkEntry* en, gpointer user) {
    go(static_cast<Fm*>(user), gtk_editable_get_text(GTK_EDITABLE(en)));
}

static void activate(GtkApplication* app, gpointer user) {
    Fm* fm = static_cast<Fm*>(user);
    GtkWidget* win = gtk_application_window_new(app);
    gtk_window_set_title(GTK_WINDOW(win), "WebEmb FM");
    gtk_window_set_default_size(GTK_WINDOW(win), 960, 600);

    GtkWidget* root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    GtkWidget* bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_widget_set_margin_start(bar, 6); gtk_widget_set_margin_end(bar, 6);
    gtk_widget_set_margin_top(bar, 6);   gtk_widget_set_margin_bottom(bar, 6);
    GtkWidget* up = gtk_button_new_from_icon_name("go-up-symbolic");
    fm->entry = gtk_entry_new();
    gtk_widget_set_hexpand(fm->entry, TRUE);
    gtk_box_append(GTK_BOX(bar), up);
    gtk_box_append(GTK_BOX(bar), fm->entry);
    gtk_box_append(GTK_BOX(root), bar);

    fm->list = gtk_list_box_new();
    GtkWidget* left = gtk_scrolled_window_new();
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(left), fm->list);

    fm->icon = gtk_picture_new();
    gtk_widget_set_size_request(fm->icon, 128, 128);
    gtk_widget_set_halign(fm->icon, GTK_ALIGN_START);
    fm->info = gtk_label_new(nullptr);
    gtk_label_set_xalign(GTK_LABEL(fm->info), 0);
    gtk_label_set_yalign(GTK_LABEL(fm->info), 0);
    gtk_label_set_selectable(GTK_LABEL(fm->info), TRUE);
    gtk_label_set_wrap(GTK_LABEL(fm->info), TRUE);
    GtkWidget* right = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
    gtk_widget_set_margin_start(right, 16); gtk_widget_set_margin_end(right, 16);
    gtk_widget_set_margin_top(right, 8);
    gtk_box_append(GTK_BOX(right), fm->icon);
    gtk_box_append(GTK_BOX(right), fm->info);

    GtkWidget* paned = gtk_paned_new(GTK_ORIENTATION_HORIZONTAL);
    gtk_paned_set_start_child(GTK_PANED(paned), left);
    gtk_paned_set_end_child(GTK_PANED(paned), right);
    gtk_paned_set_position(GTK_PANED(paned), 400);
    gtk_widget_set_vexpand(paned, TRUE);
    gtk_box_append(GTK_BOX(root), paned);
    gtk_window_set_child(GTK_WINDOW(win), root);

    g_signal_connect(up, "clicked", G_CALLBACK(on_up), fm);
    g_signal_connect(fm->entry, "activate", G_CALLBACK(on_entry), fm);
    g_signal_connect(fm->list, "row-selected", G_CALLBACK(on_selected), fm);
    g_signal_connect(fm->list, "row-activated", G_CALLBACK(on_activated), fm);

    rebuild(fm);
    gtk_window_present(GTK_WINDOW(win));
}

int main(int argc, char** argv) {
    static Fm fm;
    std::error_code ec;
    fs::path start = argc > 1 ? fs::path(argv[1]) : fs::current_path(ec);
    start = fs::canonical(start, ec);
    fm.dir = (!ec && fs::is_directory(start, ec)) ? start.string() : fs::current_path().string();
    GtkApplication* app = gtk_application_new("io.webemb.fm", G_APPLICATION_NON_UNIQUE);
    g_signal_connect(app, "activate", G_CALLBACK(activate), &fm);
    int rc = g_application_run(G_APPLICATION(app), 1, argv);  // argc=1: the path is ours, not GApplication's
    g_object_unref(app);
    return rc;
}
