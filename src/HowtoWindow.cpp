#include "HowtoWindow.hpp"
#include "Registry.hpp"

#include <giomm/resource.h>

namespace acorn {

namespace {
constexpr const char* kResource = "/io/github/scott8420/Acorn/engines.md";
}

std::string HowtoWindow::text() {
    try {
        auto bytes = Gio::Resource::lookup_data_global(kResource);
        gsize n = 0;
        const auto* p = static_cast<const char*>(bytes->get_data(n));
        return p ? std::string(p, n) : std::string{};
    } catch (const Glib::Error&) {
        return {};
    }
}

HowtoWindow::HowtoWindow() {
    set_name("shell.howto");
    add_css_class("acorn");
    add_css_class("acorn-dialog");
    registry::add("shell.howto", this);

    set_title("How to Add a Database Type");
    set_modal(false);
    set_resizable(true);
    set_default_size(720, 760);
    set_hide_on_close(true);

    m_view.set_editable(false);
    m_view.set_cursor_visible(false);
    m_view.set_wrap_mode(Gtk::WrapMode::WORD_CHAR);
    m_view.set_left_margin(20);
    m_view.set_right_margin(20);
    m_view.set_top_margin(16);
    m_view.set_bottom_margin(16);
    m_view.set_pixels_below_lines(2);

    auto buf = m_view.get_buffer();
    auto h1 = buf->create_tag("h1");
    h1->property_scale() = 1.6;
    h1->property_weight() = 700;
    h1->property_pixels_below_lines() = 8;
    auto h2 = buf->create_tag("h2");
    h2->property_scale() = 1.25;
    h2->property_weight() = 700;
    h2->property_pixels_above_lines() = 12;
    h2->property_pixels_below_lines() = 4;
    buf->create_tag("bold")->property_weight() = 700;
    buf->create_tag("code")->property_family() = "monospace";
    auto block = buf->create_tag("block");
    block->property_family() = "monospace";
    block->property_left_margin() = 40;
    buf->create_tag("item")->property_left_margin() = 36;

    const std::string md = text();
    fill(md.empty() ? std::string("# How to add a database type\n\nThis page wasn't built into this copy of Acorn. "
                                  "Read ENGINES.md in Acorn's source instead.\n")
                    : md);

    m_scroll.set_child(m_view);
    m_scroll.set_policy(Gtk::PolicyType::NEVER, Gtk::PolicyType::AUTOMATIC);
    m_scroll.set_expand(true);

    m_btn_close.set_name("shell.howto.close");
    m_btn_close.set_halign(Gtk::Align::END);
    m_btn_close.set_margin(8);
    m_btn_close.signal_clicked().connect([this]() { set_visible(false); });

    m_root.append(m_scroll);
    m_root.append(m_btn_close);
    set_child(m_root);
}

HowtoWindow::~HowtoWindow() {
    registry::remove(this);
}

void HowtoWindow::show(Gtk::Window& parent) {
    set_transient_for(parent);
    present();
}

// `code` and **bold** inside one line, on top of `base_tag` ("" for none).
void HowtoWindow::inline_runs(const std::string& line, const char* base_tag) {
    auto buf = m_view.get_buffer();
    auto put = [&](const std::string& s, const char* tag) {
        if (s.empty()) return;
        std::vector<Glib::ustring> tags;
        if (*base_tag) tags.emplace_back(base_tag);
        if (tag) tags.emplace_back(tag);
        if (tags.empty()) buf->insert(buf->end(), s);
        else buf->insert_with_tags_by_name(buf->end(), s, tags);
    };
    std::size_t i = 0;
    while (i < line.size()) {
        const auto tick = line.find('`', i), star = line.find("**", i);
        const auto next = std::min(tick, star);
        if (next == std::string::npos) { put(line.substr(i), nullptr); break; }
        put(line.substr(i, next - i), nullptr);
        const bool code = next == tick;
        const std::size_t open = code ? 1 : 2;
        const auto close = line.find(code ? "`" : "**", next + open);
        if (close == std::string::npos) { put(line.substr(next), nullptr); break; }
        put(line.substr(next + open, close - next - open), code ? "code" : "bold");
        i = close + open;
    }
}

void HowtoWindow::fill(const std::string& md) {
    // Markdown wraps its source lines; the page wraps to the window. So a
    // paragraph's (or list item's) lines are joined, then drawn as one.
    auto buf = m_view.get_buffer();
    std::string para;
    const char* para_tag = "";
    auto flush = [&] {
        if (para.empty()) return;
        inline_runs(para, para_tag);
        buf->insert(buf->end(), "\n");
        para.clear();
        para_tag = "";
    };
    bool in_block = false;
    std::size_t start = 0;
    while (start < md.size()) {
        auto end = md.find('\n', start);
        if (end == std::string::npos) end = md.size();
        std::string line = md.substr(start, end - start);
        start = end + 1;
        if (line.rfind("```", 0) == 0) { flush(); in_block = !in_block; continue; }
        if (in_block) { buf->insert_with_tag(buf->end(), line + "\n", "block"); continue; }
        if (line.find_first_not_of(' ') == std::string::npos) { flush(); buf->insert(buf->end(), "\n"); continue; }
        if (line.rfind("# ", 0) == 0) { flush(); para = line.substr(2); para_tag = "h1"; flush(); continue; }
        if (line.rfind("## ", 0) == 0) { flush(); para = line.substr(3); para_tag = "h2"; flush(); continue; }
        if (line.rfind("- ", 0) == 0) { flush(); para = "\u2022 " + line.substr(2); para_tag = "item"; continue; }
        const auto text = line.substr(line.find_first_not_of(' '));
        para += (para.empty() ? "" : " ") + text;
    }
    flush();
}

}  // namespace acorn
