#pragma once
#include <gtkmm/box.h>
#include <gtkmm/button.h>
#include <gtkmm/scrolledwindow.h>
#include <gtkmm/textview.h>
#include <gtkmm/window.h>

#include <string>

namespace acorn {

// HowtoWindow -- Help -> How to Add a Database Type. Shows ENGINES.md (the
// same file GitHub shows), compiled into the binary as a resource, so the
// page in the app and the page in the repo can't drift. A little Markdown is
// drawn (headings, lists, `code`, **bold**, ``` blocks); the rest is text.
//
// Hide-on-close singleton, like ShortcutsDialog: Shell builds it once and
// re-presents it.
class HowtoWindow : public Gtk::Window {
public:
    HowtoWindow();
    ~HowtoWindow() override;
    void show(Gtk::Window& parent);

    // The page's text, from the resource ("" if it is missing).
    static std::string text();

private:
    void fill(const std::string& md);
    void inline_runs(const std::string& line, const char* base_tag);

    Gtk::Box            m_root{Gtk::Orientation::VERTICAL};
    Gtk::ScrolledWindow m_scroll;
    Gtk::TextView       m_view;
    Gtk::Button         m_btn_close{"Close"};
};

}  // namespace acorn
