#include "Shell.hpp"
#include "db/Starter.hpp"
#include "Log.hpp"
#include "db/NewFile.hpp"

#include <giomm/liststore.h>
#include <algorithm>
#include <filesystem>
#include <utility>
#include <gtkmm/filedialog.h>
#include <gtkmm/filefilter.h>
#include <gtkmm/grid.h>
#include <gtkmm/image.h>
#include <gtkmm/label.h>
#include <gtkmm/scrolledwindow.h>

// Shell_connect.cpp -- the CONNECT area (s004). Pick an engine, point it at a
// file or a server, connect READ-ONLY (RULES: the data is sacred), and read
// the schema on a worker so the window never waits on a slow server.
//
// s005b: the one exception -- an SQLite file Acorn made itself (New Database
// File stamps PRAGMA application_id 'Acor') opens read-write, behind the gate,
// with the change journal as its only door. Every other database stays
// read-only until the journal is crc'd on Scott's machine.
//
// Threading: the worker opens the connection and introspects, parks the
// results under m_result_mx and emits m_connect_done; on_connect_done runs on
// the UI thread, joins, and takes ownership. The UI never touches a connection
// the worker is still using -- the Connect button is disabled while one runs.

namespace acorn {

namespace {

Gtk::Label* field_label(const char* text) {
    auto l = Gtk::make_managed<Gtk::Label>(text);
    l->set_xalign(1.0f);
    l->add_css_class("acorn-field-label");
    return l;
}

std::string summary(const db::Table& t) {
    std::size_t pk = 0;
    for (auto& c : t.columns) pk += c.pk_position > 0;
    std::string s = std::to_string(t.columns.size()) + " column" + (t.columns.size() == 1 ? "" : "s");
    if (pk) s += " · key: " + [&] {
        std::string k;
        for (auto& n : t.primary_key()) k += (k.empty() ? "" : ", ") + n;
        return k;
    }();
    if (!t.foreign_keys.empty())
        s += " · " + std::to_string(t.foreign_keys.size()) + " link" +
             (t.foreign_keys.size() == 1 ? "" : "s");
    if (!t.indexes.empty())
        s += " · " + std::to_string(t.indexes.size()) + " index" +
             (t.indexes.size() == 1 ? "" : "es");
    return s;
}

}  // namespace

void Shell::build_connect_page() {  // connect: the Connect area
    m_connect_page.set_margin(28);

    // Hero: emblem + title.
    auto hero = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 16);
    auto emblem = Gtk::make_managed<Gtk::Image>();
    emblem->set_from_icon_name("acorn-badge");
    emblem->set_pixel_size(56);
    emblem->add_css_class("acorn-hero-icon");
    auto titles = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::VERTICAL, 2);
    auto title = Gtk::make_managed<Gtk::Label>("Connect");
    title->set_xalign(0.0f);
    title->add_css_class("acorn-hero-title");
    auto sub = Gtk::make_managed<Gtk::Label>(
        "Open a database to look around. Acorn only reads it -- except one Acorn made itself, "
        "where every change goes through the journal and can be undone.");
    sub->set_xalign(0.0f);
    sub->set_wrap(true);
    sub->add_css_class("acorn-hero-sub");
    titles->append(*title);
    titles->append(*sub);
    hero->append(*emblem);
    hero->append(*titles);
    m_connect_page.append(*hero);

    // The engines this machine can actually run.
    m_loader.scan(db::Loader::default_dirs());
    for (auto& r : m_loader.rejected())
        if (auto lg = log::get(log::Area::App))
            lg->warn("engine not loaded: {} -- {}", r.file.string(), r.reason);
    m_engines = m_loader.engines();
    // SQLite first: it is the default for new solutions and needs no server.
    std::stable_sort(m_engines.begin(), m_engines.end(), [](db::Engine* a, db::Engine* b) {
        return (a->id() == "sqlite") > (b->id() == "sqlite");
    });
    m_engine_names = Gtk::StringList::create({});
    for (auto* e : m_engines) m_engine_names->append(e->name());
    m_engine_pick.set_model(m_engine_names);
    m_engine_pick.set_name("shell.connect.engine");
    if (auto lg = log::get(log::Area::App)) lg->info("{} engine(s) loaded", m_engines.size());

    // The form, on a calm panel.
    auto panel = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::VERTICAL, 10);
    panel->add_css_class("acorn-panel");
    panel->set_size_request(480, -1);
    panel->set_hexpand(false);   // explicit: its entries would otherwise propagate expand

    auto engine_row = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 10);
    auto el = field_label("Engine");
    el->set_size_request(90, -1);
    m_engine_pick.set_hexpand(true);
    engine_row->append(*el);
    engine_row->append(m_engine_pick);
    panel->append(*engine_row);

    // File engines: a path + Open...
    auto file_row = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 10);
    auto fl = field_label("File");
    fl->set_size_request(90, -1);
    m_path.set_hexpand(true);
    m_path.set_placeholder_text("/path/to/database.sqlite");
    m_path.signal_activate().connect(sigc::mem_fun(*this, &Shell::on_connect));
    m_browse.set_label("Open…");
    m_browse.signal_clicked().connect(sigc::mem_fun(*this, &Shell::on_browse_file));
    file_row->append(*fl);
    file_row->append(m_path);
    file_row->append(m_browse);
    m_new_file.set_label("New…");
    m_new_file.set_tooltip_text("Make a new, empty SQLite database file (Ctrl+N)");
    m_new_file.set_action_name("win.new-file");
    file_row->append(m_new_file);
    m_file_rows.append(*file_row);
    panel->append(m_file_rows);

    // Server engines: host / port / database / user / password.
    auto grid = Gtk::make_managed<Gtk::Grid>();
    grid->set_row_spacing(6);
    grid->set_column_spacing(10);
    int row = 0;
    const auto add = [&](const char* label, Gtk::Entry& e, const char* hint) {
        auto l = field_label(label);
        l->set_size_request(90, -1);
        e.set_hexpand(true);
        e.set_placeholder_text(hint);
        e.signal_activate().connect(sigc::mem_fun(*this, &Shell::on_connect));
        grid->attach(*l, 0, row);
        grid->attach(e, 1, row);
        ++row;
    };
    add("Host", m_host, "localhost");
    add("Port", m_port, "default");
    add("Database", m_database, "leave empty to list them; a new name, then New Database");
    add("User", m_user, "user name");
    add("Password", m_password, "from the keyring, if remembered");
    m_password.set_visibility(false);
    m_password.set_input_purpose(Gtk::InputPurpose::PASSWORD);
    m_remember.set_label("Remember the password in the GNOME keyring");
    m_remember.set_active(true);
    grid->attach(m_remember, 1, row);
    m_server_rows.append(*grid);
    panel->append(m_server_rows);

    auto actions = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 10);
    m_connect.set_label("Connect");
    m_connect.add_css_class("acorn-primary");
    m_connect.signal_clicked().connect(sigc::mem_fun(*this, &Shell::on_connect));
    auto badge = Gtk::make_managed<Gtk::Label>("READ-ONLY");
    badge->add_css_class("acorn-badge");
    badge->set_valign(Gtk::Align::CENTER);
    actions->append(m_connect);
    actions->append(*badge);
    {   // Server engines: New Database ▾ -- makes the database named in the Database box.
        auto nm = Gio::Menu::create();
        nm->append("Empty", "win.new-server-db");
        nm->append("Address Book", "win.new-server-address-book");
        m_new_server_db.set_label("New Database");
        m_new_server_db.set_menu_model(nm);
        m_new_server_db.set_tooltip_text("Make a new database on this server, named as in the Database box. "
                                         "Acorn never touches a database that is already there.");
        m_new_server_db.set_hexpand(true);
        m_new_server_db.set_halign(Gtk::Align::END);
        actions->append(m_new_server_db);
    }
    panel->append(*actions);

    m_status.set_xalign(0.0f);
    m_status.set_wrap(true);
    m_status.add_css_class("acorn-status");
    panel->append(m_status);

    // A server database that isn't there: offer to make it, right here.
    m_create_empty.set_label("Create It Empty");
    m_create_empty.add_css_class("acorn-primary");
    m_create_empty.signal_clicked().connect([this] { m_create_offer.set_visible(false); new_server_database(false); });
    m_create_book.set_label("Create It as an Address Book");
    m_create_book.signal_clicked().connect([this] { m_create_offer.set_visible(false); new_server_database(true); });
    m_create_offer.append(m_create_empty);
    m_create_offer.append(m_create_book);
    m_create_offer.set_visible(false);
    panel->append(m_create_offer);

    // Recent connections, beside the form (s004b). A click connects again;
    // the x forgets it (and its stored password).
    auto recent = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::VERTICAL, 6);
    recent->add_css_class("acorn-panel");
    recent->set_hexpand(true);
    recent->set_size_request(240, -1);
    auto rt = Gtk::make_managed<Gtk::Label>("Recent");
    rt->set_xalign(0.0f);
    rt->add_css_class("acorn-field-label");
    auto rscroll = Gtk::make_managed<Gtk::ScrolledWindow>();
    rscroll->set_policy(Gtk::PolicyType::NEVER, Gtk::PolicyType::AUTOMATIC);
    rscroll->set_vexpand(true);
    rscroll->set_min_content_height(120);
    m_recent_list.set_selection_mode(Gtk::SelectionMode::NONE);
    m_recent_list.set_activate_on_single_click(true);
    m_recent_list.signal_row_activated().connect([this](Gtk::ListBoxRow* row) {
        const int i = row ? row->get_index() : -1;
        if (i >= 0 && static_cast<std::size_t>(i) < m_recents.size())
            on_recent_open(m_recents[i].key());
    });
    rscroll->set_child(m_recent_list);
    recent->append(*rt);
    recent->append(*rscroll);

    auto top = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 14);
    top->append(*panel);
    top->append(*recent);
    m_connect_page.append(*top);

    // What we found: tables and views, on their own panel.
    auto found = Gtk::make_managed<Gtk::ScrolledWindow>();
    found->set_policy(Gtk::PolicyType::NEVER, Gtk::PolicyType::AUTOMATIC);
    found->set_vexpand(true);
    found->add_css_class("acorn-panel");
    m_tables.set_selection_mode(Gtk::SelectionMode::NONE);
    m_tables.set_activate_on_single_click(true);
    m_tables.signal_row_activated().connect([this](Gtk::ListBoxRow* row) {   // s004c
        const int i = row ? row->get_index() : -1;
        if (!m_db_list.empty()) {   // the server's databases: pick one, open it
            if (i >= 0 && static_cast<std::size_t>(i) < m_db_list.size()) {
                m_database.set_text(m_db_list[i].name);
                on_connect();
            }
            return;
        }
        if (i >= 0 && static_cast<std::size_t>(i) < m_schema.tables.size())
            open_table(m_schema.tables[i].name);
    });
    found->set_child(m_tables);
    m_connect_page.append(*found);

    m_engine_pick.property_selected().signal_changed().connect(
        sigc::mem_fun(*this, &Shell::on_engine_changed));
    m_connect_done.connect(sigc::mem_fun(*this, &Shell::on_connect_done));

    if (m_engines.empty()) {
        m_connect.set_sensitive(false);
        set_status("No database engines were found. Reinstall Acorn, or check the log.", "error");
    }
    on_engine_changed();
    show_schema();

    m_stack.add(m_connect_page, "connect", "Connect");
}

void Shell::on_engine_changed() {  // connect: file vs server rows
    const auto i = m_engine_pick.get_selected();
    db::Engine* e = i < m_engines.size() ? m_engines[i] : nullptr;
    const bool server = e && e->caps().needs_server;
    m_file_rows.set_visible(!server);
    m_server_rows.set_visible(server);
    const bool makes = server && db::can_make_databases(e->dialect());
    m_new_server_db.set_visible(makes);
    m_database.set_placeholder_text(makes ? "leave empty to list them; a new name, then New Database"
                                          : "leave empty to list them");
    m_create_offer.set_visible(false);
    if (e && server)
        m_port.set_placeholder_text(e->dialect() == db::Dialect::MariaDB     ? "3306"
                                    : e->dialect() == db::Dialect::SQLServer ? "1433"
                                                                             : "5432");
}

void Shell::on_new_file() { new_file_dialog(false); }            // connect: Ctrl+N -- an empty file
void Shell::on_new_address_book() { new_file_dialog(true); }     // connect: s009b -- the Address Book starter

void Shell::new_file_dialog(bool starter) {  // connect: make an SQLite file, open it (starter: then fill it)
    // s005a. db::new_file is the one place Acorn creates a database, and it
    // refuses ANY existing path -- even if the save dialog's own "Replace?"
    // was answered yes. Nothing existing is ever overwritten.
    db::Engine* e = pick_sqlite();
    m_stack.set_visible_child("connect");
    if (!e) { set_status("No file engine (SQLite) is installed.", "error"); return; }

    auto dialog = Gtk::FileDialog::create();
    dialog->set_title(starter ? "New address book" : "New database file");
    dialog->set_initial_name(starter ? "address-book.sqlite" : "untitled.sqlite");
    dialog->set_accept_label("Create");
    dialog->save(*this, [this, dialog, e, starter](const Glib::RefPtr<Gio::AsyncResult>& res) {
        std::filesystem::path path;
        try {
            auto f = dialog->save_finish(res);
            if (!f) return;
            path = f->get_path();
        } catch (const Glib::Error&) {
            return;   // cancelled
        }
        if (path.extension().empty()) path += ".sqlite";
        auto made = db::new_file(*e, path);
        if (auto lg = log::get(log::Area::App))
            lg->info("new file {}: {}", path.string(), made ? "created" : made.error().message);
        if (!made) {
            set_status("Not created: " + made.error().message +
                       (made.error().code == db::Error::Code::Exists ? ". Use Open… to look at it." : ""),
                       "error");
            return;
        }
        m_path.set_text(path.string());
        m_pending_starter = starter;   // s009b: filled once it is open read-write
        on_connect();   // the normal open (stamped -> read-write behind the gate); it becomes a recent
    });
}

void Shell::new_server_database(bool starter) {  // connect: make the named database on the server, open it
    // db::new_server_database refuses a name that is taken, so like New
    // Database File it never touches anything already there. It runs on the
    // connect worker (a server can be slow); the password comes the usual way.
    const auto i = m_engine_pick.get_selected();
    db::Engine* e = i < m_engines.size() ? m_engines[i] : nullptr;
    m_stack.set_visible_child("connect");
    if (!e || !e->caps().needs_server) { set_status("Pick a server engine first (MySQL / MariaDB or PostgreSQL).", "error"); return; }
    if (!db::can_make_databases(e->dialect())) { set_status("Acorn reads " + e->name() + " databases but can't make one yet.", "error"); return; }
    const std::string name = m_database.get_text();
    if (auto why = db::check_database_name(e->dialect(), name); !why.empty()) { set_status(why + ".", "error"); return; }
    if (m_worker.joinable()) return;
    m_create_offer.set_visible(false);
    m_pending_create = name;
    m_pending_starter = starter;   // filled once it is open read-write
    on_connect();
}

void Shell::on_browse_file() {  // connect: pick a database file (SQLite, DuckDB)
    auto dialog = Gtk::FileDialog::create();
    dialog->set_title("Open a database");
    auto filters = Gio::ListStore<Gtk::FileFilter>::create();
    auto any = Gtk::FileFilter::create();
    any->set_name("Database files");
    auto lite = Gtk::FileFilter::create();
    lite->set_name("SQLite databases");
    for (auto p : {"*.sqlite", "*.sqlite3", "*.db", "*.db3"}) { lite->add_pattern(p); any->add_pattern(p); }
    auto duck = Gtk::FileFilter::create();
    duck->set_name("DuckDB databases");
    for (auto p : {"*.duckdb", "*.ddb"}) { duck->add_pattern(p); any->add_pattern(p); }
    auto all = Gtk::FileFilter::create();
    all->set_name("All files");
    all->add_pattern("*");
    filters->append(any);
    filters->append(lite);
    if (engine_by_id("duckdb")) filters->append(duck);
    filters->append(all);
    dialog->set_filters(filters);
    dialog->open(*this, [this, dialog](const Glib::RefPtr<Gio::AsyncResult>& res) {
        try {
            if (auto f = dialog->open_finish(res)) {
                m_path.set_text(f->get_path());
                on_connect();
            }
        } catch (const Glib::Error&) {
            // Cancelled or dismissed -- nothing to do.
        }
    });
}

void Shell::on_open_file() {  // connect: Ctrl+O -- the file dialog; the file's ending picks its engine
    if (auto* cur = current_engine(); !cur || cur->caps().needs_server) pick_sqlite();
    m_stack.set_visible_child("connect");
    on_browse_file();
}

db::Engine* Shell::current_engine() const {  // connect
    const auto i = m_engine_pick.get_selected();
    return i < m_engines.size() ? m_engines[i] : nullptr;
}

// SQLite by its dialect, not "the first file engine": DuckDB is a file engine
// too, and sorts first.
db::Engine* Shell::pick_sqlite() {  // connect
    for (std::size_t i = 0; i < m_engines.size(); ++i)
        if (m_engines[i]->dialect() == db::Dialect::SQLite) { m_engine_pick.set_selected(i); return m_engines[i]; }
    return nullptr;
}

// A file's ending picks its engine: .duckdb / .ddb -> DuckDB, .sqlite & co ->
// SQLite. Only between file engines; a server pick is left alone.
void Shell::pick_file_engine_by_ending() {  // connect
    auto* cur = current_engine();
    if (!cur || cur->caps().needs_server) return;
    const auto ext = std::filesystem::path(m_path.get_text().raw()).extension().string();
    const bool duck = ext == ".duckdb" || ext == ".ddb";
    const bool lite = ext == ".sqlite" || ext == ".sqlite3" || ext == ".db" || ext == ".db3";
    if (lite && cur->dialect() != db::Dialect::SQLite) pick_sqlite();
    if (duck && cur->dialect() != db::Dialect::DuckDB)
        for (std::size_t i = 0; i < m_engines.size(); ++i)
            if (m_engines[i]->dialect() == db::Dialect::DuckDB) { m_engine_pick.set_selected(i); break; }
}

db::Engine* Shell::engine_by_id(const std::string& id) const {  // connect
    for (auto* e : m_engines)
        if (e->id() == id) return e;
    return nullptr;
}

void Shell::fill_form(const core::SavedConnection& c) {  // connect: a recent -> the form
    for (std::size_t i = 0; i < m_engines.size(); ++i)
        if (m_engines[i]->id() == c.engine) { m_engine_pick.set_selected(i); break; }
    if (c.is_file()) {
        m_path.set_text(c.path);
    } else {
        m_host.set_text(c.host);
        m_port.set_text(c.port > 0 ? std::to_string(c.port) : "");
        m_database.set_text(c.database);
        m_user.set_text(c.user);
        m_password.set_text("");   // the keyring supplies it
    }
}

void Shell::on_connect() {  // connect: read the form -> keyring -> start
    if (m_worker.joinable()) return;                 // one at a time
    if (m_pending_create.empty()) m_create_offer.set_visible(false);
    pick_file_engine_by_ending();
    const auto i = m_engine_pick.get_selected();
    if (i >= m_engines.size()) return;
    db::Engine* e = m_engines[i];

    db::ConnectParams p;                             // read_only = true by default
    core::SavedConnection saved;
    saved.engine = e->id();
    if (e->caps().needs_server) {
        p.host = m_host.get_text();
        p.port = std::atoi(m_port.get_text().c_str());
        p.database = m_database.get_text();
        p.user = m_user.get_text();
        p.password = m_password.get_text();
        // A typed password stays in its box while Acorn is open, so a retry
        // or a Create needs no retyping; it goes to the keyring, never a file.
        saved.host = p.host;
        saved.port = p.port;
        saved.database = p.database;
        saved.user = p.user;
    } else {
        p.path = m_path.get_text();
        if (p.path.empty()) { set_status("Choose a database file first.", "error"); return; }
        saved.path = p.path;
    }
    m_conn_label = e->name() + " — " + saved.label();
    m_pending = saved;
    m_pending_remember = e->caps().needs_server && m_remember.get_active();
    m_pending_password = p.password;
    m_pending_from_keyring = false;
    m_connect.set_sensitive(false);

    // A server with no typed password: ask the keyring first (async -- a
    // locked keyring may prompt). Nothing stored -> try without one; some
    // servers trust local users.
    if (e->caps().needs_server && p.password.empty()) {
        set_status("Looking up the password in the keyring…", "");
        std::weak_ptr<bool> alive = m_alive;
        keyring::lookup(account_for(saved),
            [this, alive, e, p](std::optional<std::string> pw, std::string err) mutable {
                if (alive.expired() || !*alive.lock()) return;
                if (!err.empty())
                    if (auto lg = log::get(log::Area::App)) lg->warn("keyring lookup: {}", err);
                if (pw) {
                    p.password = std::move(*pw);
                    m_pending_from_keyring = true;
                }
                start_connect(e, std::move(p));
            });
        return;
    }
    start_connect(e, std::move(p));
}

void Shell::start_connect(db::Engine* e, db::ConnectParams p) {  // connect: open + introspect on a worker
    set_status("Connecting to " + m_conn_label + "…", "");
    m_pending_engine = e;
    std::string create = std::exchange(m_pending_create, std::string{});
    if (!create.empty()) set_status("Making the database " + create + " on " + m_conn_label + "…", "");
    if (auto lg = log::get(log::Area::App))
        lg->info("connect: {}{}", m_conn_label,
                 m_pending_from_keyring ? " [password from keyring]" : "");

    m_worker = std::thread([this, e, p = std::move(p), create = std::move(create)]() mutable {
        std::unique_ptr<db::Connection> conn;
        db::Schema schema;
        std::string error;
        bool writable = false;
        if (create.empty() && e->caps().needs_server && p.database.empty()) {   // no name: list the databases
            auto dbs = db::list_databases(*e, p);
            std::fill(p.password.begin(), p.password.end(), '\0');
            {
                std::lock_guard lk(m_result_mx);
                m_result_conn.reset();
                m_result_error = dbs ? std::string{} : dbs.error().message;
                m_result_writable = false;
                m_result_missing = false;
                m_result_dbs = dbs ? std::move(*dbs) : std::vector<db::DatabaseInfo>{};
            }
            m_connect_done.emit();
            return;
        }
        if (!create.empty()) {   // New Database on a server: make it (stamped) first
            if (auto made = db::new_server_database(*e, p, create); !made) {
                {
                    std::lock_guard lk(m_result_mx);
                    m_result_conn.reset();
                    m_result_error = "the database wasn't made: " + made.error().message;
                    m_result_writable = false;
                    m_result_missing = false;
                }
                std::fill(p.password.begin(), p.password.end(), '\0');
                m_connect_done.emit();
                return;
            }
        }
        auto c = e->open(p);
        // s005b: a database Acorn made (an SQLite file stamped 'Acor', a
        // server database with the acorn_stamp table) reopens read-write.
        // The stamp is read on the read-only connection first, so nothing
        // else is ever opened writable.
        if (c && db::acorn_made(**c, e->dialect())) {
            db::ConnectParams w = p;
            w.read_only = false;
            if (auto rw = e->open(w)) { c = std::move(rw); writable = true; }
        }
        std::fill(p.password.begin(), p.password.end(), '\0');
        p.password.clear();
        const bool missing = !c && e->caps().needs_server && c.error().code == db::Error::Code::NotFound;
        if (c) {
            if (auto s = (*c)->introspect()) {
                conn = std::move(*c);
                schema = std::move(*s);
            } else {
                error = s.error().message;
            }
        } else {
            error = c.error().message;
        }
        {
            std::lock_guard lk(m_result_mx);
            m_result_conn = std::move(conn);
            m_result_schema = std::move(schema);
            m_result_error = std::move(error);
            m_result_writable = writable;
            m_result_missing = missing;
        }
        m_connect_done.emit();
    });
}

void Shell::on_connect_done() {  // connect: back on the UI thread
    if (m_worker.joinable()) m_worker.join();
    m_connect.set_sensitive(true);
    std::unique_ptr<db::Connection> conn;
    std::string error;
    bool writable = false, missing = false;
    std::optional<std::vector<db::DatabaseInfo>> listed;
    {
        std::lock_guard lk(m_result_mx);
        conn = std::move(m_result_conn);
        error = std::move(m_result_error);
        writable = m_result_writable;
        missing = m_result_missing;
        listed = std::exchange(m_result_dbs, std::nullopt);
        if (conn) m_schema = std::move(m_result_schema);
    }
    const std::string typed = std::exchange(m_pending_password, std::string{});
    const bool starter = std::exchange(m_pending_starter, false);   // s009b
    const bool sample = std::exchange(m_pending_sample, false);     // s010f
    if (listed) {   // the Database box was empty: the server's databases, to pick from
        if (!error.empty()) {
            set_status("Could not list the databases: " + error, "error");
            return;
        }
        m_db_list = std::move(*listed);
        m_db_list_where = m_conn_label;
        const auto* eng = current_engine();
        const bool makes = eng && db::can_make_databases(eng->dialect());
        set_status(m_db_list.empty()
                       ? std::string("Connected, but there are no databases here you may open.") +
                             (makes ? " Type a name in Database and press New Database to make one." : "")
                       : std::to_string(m_db_list.size()) + " database" + (m_db_list.size() == 1 ? "" : "s") +
                             " on this server -- click one to open it" +
                             (makes ? ", or type a new name and press New Database." : "."),
                   "ok");
        show_database_list();
        return;
    }
    if (!conn && missing && current_engine() && db::can_make_databases(current_engine()->dialect())) {
        // The server is there, the database isn't: offer to make it.
        set_status("There is no database " + m_pending.database + " on " +
                   (m_pending.host.empty() ? std::string("this server") : m_pending.host) +
                   " yet. Create it? Acorn can then change it, every step undoable.", "");
        m_create_offer.set_visible(true);
        if (auto lg = log::get(log::Area::App)) lg->info("connect: no database {} -- offered to create it", m_pending.database);
        return;
    }
    if (!conn) {
        set_status("Could not connect: " + error +
                   (m_pending_from_keyring ? " (The stored password may be out of date -- type it again.)" : ""),
                   "error");
        if (auto lg = log::get(log::Area::App)) lg->warn("connect failed: {}", error);
        return;
    }
    m_db_list.clear();   // a database is open: the panel shows its tables again
    // s005b: the old journal goes first (it holds the old gate); the new
    // connection is a gate with a fresh journal -- no step carries over.
    m_journal.reset();
    m_conn = std::make_unique<db::Gate>(std::move(conn));
    m_writable = writable && !m_conn->read_only();
    attach_journal(m_pending_engine);
    open_solution(m_pending);   // s009: its .acorn -- box places in the Graph
    // s009b: a new Address Book -- made through the door, then the journal
    // cleared: the starter is not the user's step to undo.
    std::string starter_note;
    bool starter_ok = true;
    if (starter && m_writable && m_journal) {
        auto r = sample ? db::make_sample(*m_journal) : db::make_address_book(*m_journal);
        m_journal->clear();
        if (auto again = m_conn->introspect()) m_schema = std::move(*again);
        starter_ok = r.has_value();
        starter_note = !r ? std::string(sample ? "The sample" : "The Address Book") + " wasn't filled in: " + r.error().message + "."
                       : sample ? "Acorn's sample Address Book -- twelve made-up people, their addresses and phones. "
                                  "Try anything: every change can be undone (Ctrl+Z). Connect opens your own databases."
                                : "A new Address Book: contacts, their addresses and phones, and three made-up people to "
                                  "delete when you like.";
        if (auto lg = log::get(log::Area::App))
            lg->info("starter: {}: {}", sample ? "sample" : "address book", r ? "made" : r.error().message);
    } else if (sample) {   // s010f: the sample again -- as it was left
        starter_note = "Acorn's sample Address Book, as you left it. Connect opens your own databases; "
                       "Menu -> Open the Sample at Startup turns this off.";
    }
    // s010f: the sample's Form opens on its Contact Card (until another is picked).
    if (sample && !m_layout_pick.count("contacts") && m_solution.layout("contacts", db::kSampleLayoutName))
        m_layout_pick["contacts"] = db::kSampleLayoutName;

    // It worked: remember the connection (never the password), and settle the
    // keyring the way the checkbox says.
    remember_connection(m_pending);
    if (!m_pending.is_file()) {
        const auto acct = account_for(m_pending);
        if (m_pending_remember && !typed.empty()) {
            keyring::store(acct, typed, [](bool ok, std::string err) {
                if (auto lg = log::get(log::Area::App)) {
                    if (ok) lg->info("password stored in the keyring");
                    else lg->warn("keyring store failed: {}", err);
                }
            });
        } else if (!m_pending_remember) {
            keyring::clear(acct, [](bool removed, std::string err) {
                if (auto lg = log::get(log::Area::App))
                    if (removed || !err.empty())
                        lg->info("keyring clear: {}", err.empty() ? "removed" : err);
            });
        }
    }
    std::size_t tables = 0, views = 0;
    for (auto& t : m_schema.tables) (t.kind == db::Table::Kind::View ? views : tables)++;
    set_status("Connected to " + m_conn_label +
               (m_writable ? " (made by Acorn -- changes allowed, each one can be undone): "
                           : " (read-only): ") + std::to_string(tables) +
               " table" + (tables == 1 ? "" : "s") + ", " + std::to_string(views) + " view" +
               (views == 1 ? "" : "s") + ".", "ok");
    set_title("Acorn — " + m_conn_label);
    show_schema();
    rebuild_table_list();   // s004c: the Tables area follows the connection
    m_browse_table.clear(); // s006b: a new connection starts Browse fresh
    m_browse_sel.clear();
    rebuild_browse_pick();
    if (!starter_note.empty()) {   // s009b: land on the people
        open_browse("contacts");
        m_lay_table = "contacts";   // s010f: Layouts shows the people too (its Contact Card, for the sample)
        m_lay_picks.clear();
        paint_layouts();
        journal_note(starter_note, starter_ok ? "ok" : "error");
    }
}

void Shell::show_database_list() {  // connect: the server's databases, one row each
    while (auto* child = m_tables.get_first_child()) m_tables.remove(*child);
    for (const auto& d : m_db_list) {
        auto row = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 10);
        row->set_margin(6);
        auto name = Gtk::make_managed<Gtk::Label>(d.name);
        name->set_xalign(0.0f);
        name->set_hexpand(true);
        name->set_ellipsize(Pango::EllipsizeMode::END);
        row->append(*name);
        if (!d.known) { m_tables.append(*row); continue; }
        auto b = Gtk::make_managed<Gtk::Label>(d.acorn ? "MADE BY ACORN" : "READ-ONLY");
        b->add_css_class("acorn-badge");
        b->set_tooltip_text(d.acorn ? "Acorn made it: changes allowed, each one undoable"
                                    : "Acorn only reads a database it didn't make");
        row->append(*b);
        m_tables.append(*row);
    }
}

void Shell::show_schema() {  // connect: paint the table list
    paint_graph();   // s008b: the graph follows the schema
    paint_layouts(); // s010b: and the layouts
    if (m_stack.get_visible_child_name() == "accounts") paint_accounts();   // s019a
    if (!m_db_list.empty()) { show_database_list(); return; }
    while (auto* child = m_tables.get_first_child()) m_tables.remove(*child);
    if (m_schema.tables.empty()) {
        auto empty = Gtk::make_managed<Gtk::Label>(
            m_conn ? "This database has no tables yet." : "Tables and views appear here once you connect.");
        empty->add_css_class("acorn-status");
        empty->set_margin(12);
        m_tables.append(*empty);
        return;
    }
    for (auto& t : m_schema.tables) {
        auto row = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 10);
        row->set_margin(6);
        auto name = Gtk::make_managed<Gtk::Label>(t.name);
        name->set_xalign(0.0f);
        name->set_size_request(200, -1);
        name->set_ellipsize(Pango::EllipsizeMode::END);
        auto info = Gtk::make_managed<Gtk::Label>(summary(t));
        info->set_xalign(0.0f);
        info->set_hexpand(true);
        info->add_css_class("acorn-status");
        row->append(*name);
        row->append(*info);
        if (t.kind == db::Table::Kind::View) {
            auto b = Gtk::make_managed<Gtk::Label>("VIEW");
            b->add_css_class("acorn-badge");
            row->append(*b);
        }
        m_tables.append(*row);
    }
}

void Shell::set_status(const std::string& text, const char* kind) {  // connect: "", "ok", "error"
    m_status.set_text(text);
    m_status.remove_css_class("ok");
    m_status.remove_css_class("error");
    if (kind && *kind) m_status.add_css_class(kind);
}

}  // namespace acorn
