R"WEBEMB(// WebEmb runtime: maps its own executable, reads META, serves ROMFS over webemb://
#include "format.hpp"

#include <fcntl.h>
#include <gtk/gtk.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <webkit2/webkit2.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>

using namespace webemb;

namespace {

struct App {
    const std::uint8_t* base = nullptr;
    std::size_t size = 0;
    const std::uint8_t* rom = nullptr;
    std::size_t rom_size = 0;
    const std::uint8_t* index = nullptr;
    std::uint32_t count = 0;
    MetaHeader meta{};
    std::string title;
};

bool fail(const char* msg) {
    std::fprintf(stderr, "webemb: %s\n", msg);
    return false;
}

bool load_self(App& a) {
    int fd = open("/proc/self/exe", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return fail("cannot open /proc/self/exe");
    struct stat st{};
    if (fstat(fd, &st) != 0) { close(fd); return fail("fstat failed"); }
    a.size = static_cast<std::size_t>(st.st_size);
    if (a.size <= META_SIZE) { close(fd); return fail("file too small"); }
    void* m = mmap(nullptr, a.size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (m == MAP_FAILED) return fail("mmap failed");
    a.base = static_cast<const std::uint8_t*>(m);

    const std::uint8_t* blk = a.base + a.size - META_SIZE;
    if (std::memcmp(blk + META_SIZE - MAGIC_LEN, META_MAGIC, MAGIC_LEN) != 0) return fail("META magic not found");
    std::memcpy(&a.meta, blk, sizeof(MetaHeader));
    if (a.meta.version != META_VERSION) return fail("unsupported META version");
    if (meta_crc(blk) != a.meta.crc32) return fail("META checksum mismatch");

    const MetaHeader& h = a.meta;
    std::uint64_t strs = std::uint64_t(h.title_len) + h.author_len + h.company_len + h.version_len + h.url_len + h.svg_len;
    if (strs > META_PAYLOAD_MAX) return fail("META strings out of range");
    a.title.assign(reinterpret_cast<const char*>(blk + sizeof(MetaHeader)), h.title_len);

    std::uint64_t limit = a.size - META_SIZE;
    if (h.romfs_offset > limit || h.romfs_size > limit - h.romfs_offset || h.romfs_size < sizeof(RomHeader))
        return fail("ROMFS range invalid");
    a.rom = a.base + h.romfs_offset;
    a.rom_size = h.romfs_size;

    RomHeader rh;
    std::memcpy(&rh, a.rom, sizeof rh);
    if (std::memcmp(rh.magic, "WEBROMFS", 8) != 0 || rh.version != 1) return fail("bad ROMFS header");
    if (rh.index_off > a.rom_size || std::uint64_t(rh.count) * sizeof(RomEntry) > a.rom_size - rh.index_off)
        return fail("ROMFS index out of range");
    a.index = a.rom + rh.index_off;
    a.count = rh.count;
    return true;
}

bool entry_at(const App& a, std::uint32_t i, RomEntry& e, std::string_view& path) {
    std::memcpy(&e, a.index + std::size_t(i) * sizeof(RomEntry), sizeof e);
    if (e.path_off > a.rom_size || e.path_len > a.rom_size - e.path_off) return false;
    path = std::string_view(reinterpret_cast<const char*>(a.rom + e.path_off), e.path_len);
    return true;
}

const RomEntry* find_file(const App& a, std::string_view key, RomEntry& out) {
    std::uint32_t lo = 0, hi = a.count;
    while (lo < hi) {
        std::uint32_t mid = lo + (hi - lo) / 2;
        std::string_view p;
        if (!entry_at(a, mid, out, p)) return nullptr;
        int c = p.compare(key);
        if (c == 0) {
            if (out.data_off > a.rom_size || out.size > a.rom_size - out.data_off) return nullptr;
            return &out;
        }
        if (c < 0) lo = mid + 1; else hi = mid;
    }
    return nullptr;
}

const char* mime_for(std::string_view p) {
    struct M { std::string_view ext, mime; };
    static constexpr M table[] = {
        {"html", "text/html"}, {"htm", "text/html"}, {"js", "text/javascript"}, {"mjs", "text/javascript"},
        {"css", "text/css"}, {"json", "application/json"}, {"map", "application/json"},
        {"svg", "image/svg+xml"}, {"png", "image/png"}, {"jpg", "image/jpeg"}, {"jpeg", "image/jpeg"},
        {"gif", "image/gif"}, {"webp", "image/webp"}, {"avif", "image/avif"}, {"ico", "image/x-icon"},
        {"woff", "font/woff"}, {"woff2", "font/woff2"}, {"ttf", "font/ttf"}, {"otf", "font/otf"},
        {"wasm", "application/wasm"}, {"txt", "text/plain"}, {"xml", "application/xml"},
        {"mp3", "audio/mpeg"}, {"ogg", "audio/ogg"}, {"wav", "audio/wav"},
        {"mp4", "video/mp4"}, {"webm", "video/webm"},
    };
    auto dot = p.rfind('.');
    if (dot == std::string_view::npos) return "application/octet-stream";
    std::string_view ext = p.substr(dot + 1);
    for (const auto& m : table) if (m.ext == ext) return m.mime.data();
    return "application/octet-stream";
}

void on_scheme(WebKitURISchemeRequest* req, gpointer user) {
    const App* app = static_cast<const App*>(user);
    const char* raw = webkit_uri_scheme_request_get_path(req);
    gchar* dec = g_uri_unescape_string(raw ? raw : "", nullptr);
    std::string path = dec ? dec : "";
    g_free(dec);
    while (!path.empty() && path.front() == '/') path.erase(path.begin());
    if (path.empty() || path.back() == '/') path += "index.html";

    RomEntry e;
    if (!find_file(*app, path, e)) {
        GError* err = g_error_new_literal(G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "not found");
        webkit_uri_scheme_request_finish_error(req, err);
        g_error_free(err);
        return;
    }
    // Zero-copy: the stream points straight into the mapped executable.
    GInputStream* s = g_memory_input_stream_new_from_data(app->rom + e.data_off, static_cast<gssize>(e.size), nullptr);
    webkit_uri_scheme_request_finish(req, s, static_cast<gint64>(e.size), mime_for(path));
    g_object_unref(s);
}

void activate(GtkApplication* gapp, gpointer user) {
    App* app = static_cast<App*>(user);
    GtkWidget* win = gtk_application_window_new(gapp);
    gtk_window_set_title(GTK_WINDOW(win), app->title.c_str());
    gtk_window_set_default_size(GTK_WINDOW(win), static_cast<int>(app->meta.width), static_cast<int>(app->meta.height));
    gtk_window_set_decorated(GTK_WINDOW(win), !(app->meta.flags & FLAG_BORDERLESS));
    gtk_window_set_resizable(GTK_WINDOW(win), (app->meta.flags & FLAG_RESIZABLE) != 0);

    WebKitWebContext* ctx = webkit_web_context_new();
    webkit_web_context_register_uri_scheme(ctx, "webemb", on_scheme, app, nullptr);
    GtkWidget* view = GTK_WIDGET(g_object_new(WEBKIT_TYPE_WEB_VIEW, "web-context", ctx, nullptr));
    WebKitSettings* settings = webkit_web_view_get_settings(WEBKIT_WEB_VIEW(view));
    webkit_settings_set_enable_developer_extras(settings, (app->meta.flags & FLAG_DEVTOOLS) != 0);

    gtk_container_add(GTK_CONTAINER(win), view);
    webkit_web_view_load_uri(WEBKIT_WEB_VIEW(view), "webemb://app/index.html");
    gtk_widget_show_all(win);
    gtk_window_present(GTK_WINDOW(win));
}

}  // namespace

int main(int argc, char** argv) {
    static App app;
    if (!load_self(app)) return 1;
    GtkApplication* gapp = gtk_application_new("io.webemb.app", G_APPLICATION_NON_UNIQUE);
    g_signal_connect(gapp, "activate", G_CALLBACK(activate), &app);
    int rc = g_application_run(G_APPLICATION(gapp), argc, argv);
    g_object_unref(gapp);
    return rc;
}
)WEBEMB"