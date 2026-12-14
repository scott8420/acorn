#include "AboutWindow.hpp"
#include "widgets/Widgets.hpp"
#include "Registry.hpp"

#include <gtkmm/box.h>
#include <gtkmm/headerbar.h>
#include <gtkmm/enums.h>
#include <gtkmm/linkbutton.h>

namespace acorn {

AboutWindow::AboutWindow(Gtk::Window& parent, const std::vector<std::string>& engines) {
    set_name("shell.about");
    add_css_class("acorn");          // s020a: the skin on every window
    add_css_class("acorn-dialog");
    registry::add("shell.about", this);

    set_title("About Acorn");
    set_modal(true);
    set_resizable(false);
    set_default_size(420, 380);
    set_transient_for(parent);
    set_hide_on_close(true);   // singleton: X hides, never destructs mid-session

    // Raw Gtk::HeaderBar, matching Shell's headerbar (Cairn doesn't wrap it --
    // widen on demand, and nothing addresses it).
    auto* hb = Gtk::make_managed<Gtk::HeaderBar>();
    hb->set_show_title_buttons(true);
    set_titlebar(*hb);

    auto* page = Gtk::make_managed<widgets::Box>(
        widgets::unregistered, "shell.about.page", Gtk::Orientation::VERTICAL);
    page->set_spacing(10);
    page->set_margin(24);
    page->set_halign(Gtk::Align::CENTER);

    // Hero logo: the full-colour badge from the gresource bundle.
    auto* logo = Gtk::make_managed<widgets::Image>(widgets::unregistered, "shell.about.logo");
    logo->set_from_icon_name("acorn-badge");
    logo->set_pixel_size(88);
    logo->add_css_class("acorn-hero-icon");   // s020a: the skin's amber
    page->append(*logo);

    auto* name = Gtk::make_managed<widgets::Label>(widgets::unregistered, "shell.about.name");
    name->set_markup("<span size='xx-large' weight='bold'>Acorn</span>");
    page->append(*name);

    auto* tagline = Gtk::make_managed<widgets::Label>(
        widgets::unregistered, "shell.about.tagline", "Databases you design by drawing them.");
    tagline->add_css_class("dim-label");
    page->append(*tagline);

    auto* version = Gtk::make_managed<widgets::Label>(
        widgets::unregistered, "shell.about.version", std::string("Version ") + ACORN_VERSION);
    version->add_css_class("dim-label");
    page->append(*version);

    std::string list;
    for (std::size_t i = 0; i < engines.size(); ++i)
        list += (i == 0 ? "" : i + 1 == engines.size() ? " and " : ", ") + engines[i];
    auto* note = Gtk::make_managed<widgets::Label>(widgets::unregistered, "shell.about.note");
    note->set_wrap(true);
    note->set_justify(Gtk::Justification::CENTER);
    note->set_max_width_chars(46);
    note->set_margin_top(6);
    note->set_text(
        "Draw tables and the links between them, lay out forms, find records by filling in the form, "
        "and print reports and labels. Your data stays in a real database"
        + (list.empty() ? std::string(".") : ": " + list + ".") +
        " Acorn only reads a database it didn't make; in one it made, every change can be undone.");
    page->append(*note);

    auto* link = Gtk::make_managed<Gtk::LinkButton>("https://github.com/scott8420/acorn", "github.com/scott8420/acorn");
    page->append(*link);

    auto* licence = Gtk::make_managed<widgets::Label>(
        widgets::unregistered, "shell.about.licence", "\u00a9 2026 scott8420 \u00b7 MIT licence");
    licence->add_css_class("dim-label");
    page->append(*licence);

    auto* close_btn = Gtk::make_managed<widgets::Button>(
        widgets::unregistered, "shell.about.close", "Close");
    close_btn->add_css_class("acorn-primary");
    close_btn->set_halign(Gtk::Align::CENTER);
    close_btn->set_margin_top(8);
    close_btn->signal_clicked().connect([this]() { close(); });
    page->append(*close_btn);

    set_child(*page);
}

AboutWindow::~AboutWindow() {
    registry::remove(this);
}

}  // namespace acorn
