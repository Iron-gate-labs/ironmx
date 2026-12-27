#include "alpha_build.h"
#include "setup.h"
#include "ironmx/profile_home.h"
#include "ironmx/test_network.h"

#include <wx/app.h>
#include <wx/bmpbndl.h>
#include <wx/dcbuffer.h>
#include <wx/display.h>
#include <wx/filename.h>
#include <wx/frame.h>
#include <wx/iconbndl.h>
#include <wx/intl.h>
#include <wx/msgdlg.h>
#include <wx/statusbr.h>
#include <wx/stdpaths.h>
#include <wx/translation.h>
#include <wx/utils.h>

#include <algorithm>
#include <csignal>
#include <fstream>
#include <sstream>

using namespace ironmx;
namespace fs = std::filesystem;

namespace {

// A log-out or a "kill" ends the program from the timer. A second signal ends it at once.
volatile std::sig_atomic_t asked = 0;

void leave(int signal)
{
    asked = signal;
    std::signal(signal, SIG_DFL);
}

// The black strip above the buttons. It shows the connection, and for a few
// seconds the last thing that happened.
class Banner : public wxWindow {
public:
    explicit Banner(wxWindow *parent) : wxWindow(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxFULL_REPAINT_ON_RESIZE)
    {
        SetName(_("Connection status"));
        SetBackgroundStyle(wxBG_STYLE_PAINT);
        Bind(wxEVT_PAINT, [this](wxPaintEvent &) {
            wxAutoBufferedPaintDC dc(this);
            const auto area = GetClientRect();
            dc.SetBackground(wxBrush(ink(Surface)));
            dc.Clear();
            drawBevel(dc, area, true);
            dc.SetFont(classicFont(true));
            dc.SetTextForeground(inkOn(Indicator, ink(Surface)));
            dc.DrawText(fitText(dc, text, area.width - FromDIP(10)), FromDIP(5), (area.height - dc.GetCharHeight()) / 2);
        });
    }
    void show(const wxString &next)
    {
        if (next == text)
            return;
        text = next;
        SetLabel(text);
        SetToolTip(text);
        Refresh();
    }
private:
    wxString text;
};

class WhoisWindow : public wxDialog {
public:
    explicit WhoisWindow(wxWindow *parent) : wxDialog(parent, wxID_ANY, _("Whois"), wxDefaultPosition, parent->FromDIP(wxSize(430, 180)), wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER)
    {
        auto *layout = new wxBoxSizer(wxVERTICAL);
        SetSizer(layout);
        log = new ChatView(this, _("User information"));
        log->setLimit(100);
        layout->Add(log, 1, wxEXPAND | wxALL, 4);
        auto *close = new ClassicButton(this, _("Close"), [this] { Hide(); });
        close->setWidth(12);
        layout->Add(close, 0, wxALIGN_RIGHT | wxRIGHT | wxBOTTOM, 4);
        Bind(wxEVT_CLOSE_WINDOW, [this](wxCloseEvent &) { Hide(); });
        Bind(wxEVT_CHAR_HOOK, [this](wxKeyEvent &event) { if (event.GetKeyCode() == WXK_ESCAPE) Hide(); else event.Skip(); });
    }
    void add(std::vector<Run> runs)
    {
        log->append(std::move(runs));
        if (!IsShown())
            Show();
    }
private:
    ChatView *log;
};

class MainFrame final : public wxFrame, public Shell {
public:
    MainFrame(const fs::path &profile, bool fresh)
        : wxFrame(nullptr, wxID_ANY, "IronMX", wxDefaultPosition, wxDefaultSize), client(profile), timer(this)
    {
        if (fresh)
            client.settings.setDesktopLayout("wizard-state", "pending");
#if wxUSE_SVG
        if (const auto logo = wxBitmapBundle::FromSVG(build::iconSvg, wxSize(32, 32)); logo.IsOk()) {
            wxIconBundle icons;
            for (const auto side : {16, 32, 48, 64})
                icons.AddIcon(logo.GetIcon(wxSize(side, side)));
            SetIcons(icons);
        }
#endif
        setTheme(savedTheme(client.settings), *this);
        auto *outer = new wxBoxSizer(wxVERTICAL);
        body = new wxPanel(this);
        body->SetSizer(outer);
        auto *first = new wxBoxSizer(wxHORIZONTAL);
        banner = new Banner(body);
        first->Add(banner, 1, wxEXPAND | wxRIGHT, 2);
        const auto utility = [&](const wxString &text, Glyph icon, std::function<void()> run) {
            auto *button = new ClassicButton(body, text, std::move(run), icon);
            button->setWidth(10);
            first->Add(button, 0, wxRIGHT, 2);
            return button;
        };
        utility(_("Ignored"), Glyph::Ignored, [this] { showIgnored(); });
        utility(_("Settings"), Glyph::Settings, [this] { openSettings(""); });
        utility(_("Help"), Glyph::Help, [this] { showHelp(this); });
        outer->Add(first, 0, wxEXPAND | wxLEFT | wxTOP, 2);
        auto *second = new wxBoxSizer(wxHORIZONTAL);
        struct Entry { wxString text; Glyph icon; Page page; };
        for (const auto &entry : std::vector<Entry>{{_("Networks"), Glyph::Networks, NetworksPage}, {_("Shared Files"), Glyph::Shared, SharedPage},
             {_("Chat"), Glyph::Chat, ChatPage}, {_("Search"), Glyph::Search, SearchPage}, {_("Hotlist"), Glyph::Hotlist, HotlistPage},
             {_("Transfers"), Glyph::Transfers, TransfersPage}, {_("Bandwidth"), Glyph::Bandwidth, BandwidthPage}}) {
            auto *button = new ClassicButton(body, entry.text, [this, page = entry.page] { openPage(page); }, entry.icon);
            button->setWidth(13);
            second->Add(button, 0, wxRIGHT, 2);
            buttons[entry.page] = button;
        }
        outer->Add(second, 0, wxEXPAND | wxLEFT | wxTOP | wxBOTTOM, 2);
        split = new wxSplitterWindow(body, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxSP_LIVE_UPDATE | wxSP_3DSASH);
        split->SetMinimumPaneSize(FromDIP(120));
        split->SetSashGravity(1.0);
        outer->Add(split, 1, wxEXPAND);
        stage = new wxPanel(split);
        stage->SetSizer(new wxBoxSizer(wxVERTICAL));
        hotlist = new HotlistDock(split, client, *this);
        hotlist->Hide();
        split->Initialize(stage);
        split->Bind(wxEVT_SPLITTER_UNSPLIT, [this](wxSplitterEvent &) { buttons[HotlistPage]->setActive(false); });
        split->Bind(wxEVT_SPLITTER_DOUBLECLICKED, [](wxSplitterEvent &event) { event.Veto(); });

        networks = new NetworksView(stage, client, *this);
        shared = new SharedView(stage, client, *this);
        chat = new ChatPages(stage, client, *this);
        search = new SearchView(stage, client, *this);
        transfers = new TransfersView(stage, client, *this);
        bandwidth = new BandwidthView(stage, client, *this);
        pages = {{NetworksPage, networks}, {SharedPage, shared}, {ChatPage, chat}, {SearchPage, search}, {TransfersPage, transfers}, {BandwidthPage, bandwidth}};
        for (auto &[id, page] : pages) {
            page->Hide();
            stage->GetSizer()->Add(page, 1, wxEXPAND);
        }
        CreateStatusBar(3, wxSTB_DEFAULT_STYLE & ~wxSTB_SHOW_TIPS);
        const int widths[] = {-1, FromDIP(150), FromDIP(190)};
        SetStatusWidths(3, widths);

        client.onNotice = [this](const std::string &text) { status(display(text)); };
        client.onPublicPrimary = [this] {
            wxMessageDialog dialog(this, wxString::Format(_("You are about to join the public WinMX network as a primary user. Other primary users will see your network address and send searches through this computer.\n\n"
                                           "This is experimental. There are at most %u links, no secondary users, and at most 16 KB/s in each direction, besides answers to your own searches. "
                                           "Stop Everything (Ctrl+Shift+X) ends it at once.\n\nStart the primary connection?"), client.settings.primary().limits.checked().links), _("Experimental Primary Connection"),
                                   wxOK | wxCANCEL | wxCANCEL_DEFAULT | wxICON_WARNING);
            dialog.SetOKCancelLabels(_("Start"), _("Cancel"));
            return dialog.ShowModal() == wxID_OK;
        };
        client.onNetworks = [this] { shared->refresh(); networksChanged = true; };
        client.onContacts = [this] { hotlist->refresh(); };
        client.onShares = [this] { shared->refresh(); };
        client.onIgnored = [this] { if (ignored) ignored->refresh(); };
        client.onWhois = [this](const Peer &peer, const std::string &text, bool ok) {
            if (!whois)
                whois = new WhoisWindow(this);
            whois->add({{peerLabel(client, peer) + "  ", ChatNameInk}, {display(text), ok ? ChatInk : ChatServerInk}});
        };

        setTheme(theme(), *this);
        SetMinSize(FromDIP(wxSize(760, 480)));
        SetSize(FromDIP(wxSize(980, 660)));
        restoreGeometry();
        if (client.settings.desktopLayout("hotlist-open") == "1")
            CallAfter([this] { toggleHotlist(true); });
        showPage(NetworksPage);

        Bind(wxEVT_TIMER, [this](wxTimerEvent &) { tick(); });
        timer.Start(100);
        Bind(wxEVT_CLOSE_WINDOW, &MainFrame::closing, this);
        Bind(wxEVT_MOVE, [this](wxMoveEvent &event) { rememberBounds(); event.Skip(); });
        Bind(wxEVT_SIZE, [this](wxSizeEvent &event) { rememberBounds(); event.Skip(); });
        Bind(wxEVT_CHAR_HOOK, &MainFrame::shortcut, this);
        wxTheApp->Bind(wxEVT_CHAR_HOOK, [this](wxKeyEvent &event) { // In every window and dialog.
            if (event.GetKeyCode() == 'X' && event.ControlDown() && event.ShiftDown() && !event.AltDown())
                stopEverything();
            else
                event.Skip();
        });
        CallAfter([this] { begin(); });
    }

    // Shell
    wxWindow *window() override { return this; }

    void openPage(int page) override
    {
        if (page == HotlistPage)
            toggleHotlist(!split->IsSplit());
        else
            showPage(page);
    }

    void searchFor(const wxString &words, bool start) override
    {
        showPage(SearchPage);
        search->openSearch(words, start);
    }

    void browseUser(const Peer &peer) override
    {
        if (!client.serverOnline(peer.server) && !(peer.winmx() && client.link() == Client::Link::Online)) {
            status(_("Connect to this user's network first."));
            return;
        }
        showPage(SearchPage);
        search->openBrowse(peer);
    }

    void messageUser(const Peer &peer) override
    {
        showPage(ChatPage);
        chat->openPrivate(peer, true);
    }

    void openSettings(const char *page) override
    {
        if (std::string_view(page).rfind("help", 0) == 0) {
            showHelp(this, page);
            return;
        }
        const auto before = client.settings.wpnProfile();
        showSettings(this, client, *this, page, [this] { applied(); }, [this](const Theme &next) { preview(next); });
        preview(savedTheme(client.settings));
        const auto after = client.settings.wpnProfile();
        if (client.link() == Client::Link::Online && (before.nickname != after.nickname || before.dataPort != after.dataPort || before.lineType != after.lineType))
            status(_("The new name, port or line speed is used the next time you connect."));
    }

    bool readyToConnect() override
    {
        if (client.settings.desktopLayout("notice-cleartext") == "1")
            return true;
        wxMessageDialog dialog(this, _("These networks were made without encryption. Other people, and the servers in between, can read what you search for, write and send. "
                                       "The people you trade or chat with can see your network address.\n\nConnect?"), _("Before you connect"),
                               wxOK | wxCANCEL | wxICON_INFORMATION);
        dialog.SetOKCancelLabels(_("Connect"), _("Cancel"));
        if (dialog.ShowModal() != wxID_OK)
            return false;
        client.settings.setDesktopLayout("notice-cleartext", "1");
        return true;
    }

    bool chooseIncomingFolder() override
    {
        errorBox(this, _("Choose a folder for incoming files first."), _("Incoming Files"));
        openSettings("transfers");
        return !client.incomingFolder().empty();
    }

    void status(const wxString &text) override
    {
        SetStatusText(text, 0);
        message = text;
        messageUntil = wxGetUTCTimeMillis() + 8000;
    }

    void stopEverything() override
    {
        client.stopAll();
        chat->stopAll();
        networks->refresh();
        messageUntil = 0;
        second();
    }

    void openFile(const fs::path &file, bool folder) override
    {
        std::error_code error;
        if (!fs::exists(file, error)) {
            errorBox(this, _("It is not there any more:\n") + wxString::FromUTF8(file.u8string()));
            return;
        }
        // A downloaded program is never started by a double-click.
        const auto permissions = fs::status(file, error).permissions();
        auto extension = file.extension().u8string();
        for (auto &c : extension) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        const bool risky = std::string(" .exe .com .bat .cmd .scr .pif .msi .vbs .js .jar .sh .run .appimage .desktop .py .pl .lnk ").find(" " + extension + " ") != std::string::npos;
        if (!folder && ((!extension.empty() && risky) || (permissions & fs::perms::owner_exec) != fs::perms::none)) {
            if (!askBox(this, _("This file may be a program. Programs from strangers can harm your computer.\n\nOpen its folder instead?"), _("Open")))
                return;
            openFile(file.parent_path(), true);
            return;
        }
        if (!wxLaunchDefaultApplication(wxString::FromUTF8(file.u8string())))
            status(_("No program is set up to open this."));
    }

    ~MainFrame() override
    {
        timer.Stop();
        // The pages refer to the client, so they go first.
        DestroyChildren();
    }

private:
    Client client;
    wxTimer timer;
    wxPanel *body, *stage;
    Banner *banner;
    std::map<int, ClassicButton *> buttons;
    std::map<int, wxPanel *> pages;
    wxSplitterWindow *split;
    NetworksView *networks;
    SharedView *shared;
    ChatPages *chat;
    SearchView *search;
    TransfersView *transfers;
    BandwidthView *bandwidth;
    HotlistDock *hotlist;
    IgnoredWindow *ignored = nullptr;
    WhoisWindow *whois = nullptr;
    int current = -1;
    unsigned beats = 0;
    bool networksChanged = true, attention = false;
    wxRect bounds;
    wxString message;
    wxLongLong messageUntil = 0;
    const wxString version = wxString("IronMX v") + build::release;

    void begin()
    {
        if (wizardPending(client)) {
            bool now = false;
            const bool saved = showWizard(this, client, true, [this](const Theme &next) { preview(next); }, now);
            applied();
            if (saved && now && readyToConnect())
                client.connectWinMx();
            if (!saved)
                status(_("Setup is not finished. Settings > Setup Wizard starts it again."));
            return;
        }
        const bool ask = WpnPrimary::publicLimits() && client.settings.primary().wanted; // It starts with the Connect button only.
        if (!ask && client.settings.desktopLayout("connect-on-start") == "1" && client.settings.desktopLayout("notice-cleartext") == "1")
            client.connectWinMx();
        networks->connectAutomatic();
    }

    void applied()
    {
        shared->refresh();
        bandwidth->reload();
        search->retheme();
        networks->refresh();
        preview(savedTheme(client.settings));
    }

    void preview(const Theme &next)
    {
        setTheme(next, *this);
        chat->retheme();
        search->retheme();
        for (auto *child : GetChildren())
            child->Refresh();
        Refresh();
    }

    void showPage(int page)
    {
        current = page;
        for (auto &[id, panel] : pages)
            panel->Show(id == page);
        for (auto &[id, button] : buttons)
            if (id != HotlistPage)
                button->setActive(id == page);
        stage->Layout();
        if (page == ChatPage)
            chat->read();
        if (page == TransfersPage)
            transfers->tick();
        pages.at(page)->SetFocus();
    }

    void toggleHotlist(bool open)
    {
        if (open && !split->IsSplit()) {
            long width = FromDIP(200);
            display(client.settings.desktopLayout("hotlist-width")).ToLong(&width);
            hotlist->Show();
            split->SplitVertically(stage, hotlist, -static_cast<int>(width));
            hotlist->refresh();
        } else if (!open && split->IsSplit()) {
            client.settings.setDesktopLayout("hotlist-width", std::to_string(hotlist->GetSize().x));
            split->Unsplit(hotlist);
        }
        buttons[HotlistPage]->setActive(split->IsSplit());
        client.settings.setDesktopLayout("hotlist-open", split->IsSplit() ? "1" : "0");
    }

    void showIgnored()
    {
        if (!ignored)
            ignored = new IgnoredWindow(this, client, *this);
        ignored->refresh();
        ignored->Show();
        ignored->Raise();
    }

    void tick()
    {
        try {
            if (asked) { // Leave nothing behind on the router. Then end as the signal says.
            client.closePort();
            std::signal(asked, SIG_DFL);
            std::raise(asked);
        }
        client.poll();
            chat->tick();
            search->tick();
            ++beats;
            if (std::exchange(networksChanged, false)) {
                networks->refresh();
                chat->networkChanged();
            }
            if (beats % 5 == 0 && (current == TransfersPage || beats % 10 == 0))
                transfers->tick();
            if (beats % 10 == 0)
                second();
        } catch (const std::exception &error) { // A full disk must not end the session.
            status(display(error.what()));
        }
    }

    void second()
    {
        bandwidth->tick();
        networks->tick();
        const auto link = client.link();
        const auto now = client.link() == Client::Link::Offline && client.anyOnline()
            ? _("Ready - It is now OK to search and download.") : display(client.linkText()); // An OpenNap server is enough.
        banner->show(wxGetUTCTimeMillis() < messageUntil ? message : now);
        auto title = version;
        if (TestNetwork::current())
            title += _(" [private test network]");
        const auto rate = [](std::uint64_t value) { return value >= 1024 ? wxString::Format("%.1f KB/s", static_cast<double>(value) / 1024.0) : wxString::Format("%llu B/s", static_cast<unsigned long long>(value)); };
        if (transfers->uploading())
            title += wxString::Format(" - %u UL @ ", transfers->uploading()) + rate(transfers->uploadRate());
        if (transfers->downloading())
            title += wxString::Format(" - %u DL @ ", transfers->downloading()) + rate(transfers->downloadRate());
        if (link == Client::Link::Online)
            title += " <" + _("Online ") + duration(client.secondsOnline()) + ">";
        if (GetTitle() != title)
            SetTitle(title);
        unsigned naps = 0;
        for (const auto &[id, server] : client.servers())
            naps += server.state == ConnectionState::Connected;
        const auto put = [this](const wxString &text, int field) { if (GetStatusBar()->GetStatusText(field) != text) SetStatusText(text, field); };
        if (wxGetUTCTimeMillis() >= messageUntil)
            put(now, 0);
        put((link == Client::Link::Online ? _("WinMX online") : link == Client::Link::Working ? _("WinMX connecting") : _("WinMX offline")) +
            (naps ? wxString::Format(_(", %u OpenNap"), naps) : wxString()), 1);
        put(wxString::Format(_("%u downloads, %u uploads"), transfers->downloading(), transfers->uploading()), 2);
        if (attention != (chat->attention() && current != ChatPage)) {
            attention = !attention;
            buttons[ChatPage]->setIcon(attention ? Glyph::Message : Glyph::Chat);
            if (attention && !IsActive())
                RequestUserAttention(wxUSER_ATTENTION_INFO);
        }
    }

    TabStrip *strip() { return current == ChatPage ? &chat->strip() : current == SearchPage ? &search->strip() : nullptr; }

    void shortcut(wxKeyEvent &event)
    {
        const int key = event.GetKeyCode();
        if (event.ControlDown() && !event.AltDown()) {
            if (key >= '1' && key <= '7') {
                constexpr int order[] = {NetworksPage, SharedPage, ChatPage, SearchPage, HotlistPage, TransfersPage, BandwidthPage};
                openPage(order[key - '1']);
                return;
            }
            if (key == 'T') {
                searchFor("", false);
                return;
            }
            if (key == 'W' && strip()) {
                if (current == ChatPage) chat->closeCurrent();
                else search->closeCurrent();
                return;
            }
            if (key == WXK_TAB && strip()) {
                strip()->step(event.ShiftDown() ? -1 : 1);
                return;
            }
        }
        if (key == WXK_F1) {
            showHelp(this);
            return;
        }
        event.Skip();
    }

    void rememberBounds()
    {
        if (!IsMaximized() && !IsIconized())
            bounds = GetRect();
    }

    void restoreGeometry()
    {
        int x = 0, y = 0, width = 0, height = 0, maximized = 0;
        std::istringstream saved(client.settings.desktopLayout("window"));
        if (saved >> x >> y >> width >> height >> maximized) {
            const auto screen = wxDisplay::GetFromPoint({x, y});
            const auto least = GetMinSize();
            if (screen != wxNOT_FOUND) {
                const auto area = wxDisplay(static_cast<unsigned>(screen)).GetClientArea();
                SetSize(x, y, std::clamp(width, least.x, std::max(least.x, area.width)), std::clamp(height, least.y, std::max(least.y, area.height)));
            }
            if (maximized == 1)
                Maximize();
        }
        bounds = GetRect();
    }

    void closing(wxCloseEvent &event)
    {
        if (event.CanVeto() && client.settings.desktopLayout("confirm-exit") != "0" && client.transferring() &&
            !askBox(this, _("Files are being transferred. Downloads can go on later from where they stop.\n\nExit now?"), _("Exit IronMX"))) {
            event.Veto();
            return;
        }
        timer.Stop();
        try {
            std::ostringstream layout;
            layout << bounds.x << ' ' << bounds.y << ' ' << bounds.width << ' ' << bounds.height << ' ' << IsMaximized();
            client.settings.setDesktopLayout("window", layout.str());
            if (split->IsSplit())
                client.settings.setDesktopLayout("hotlist-width", std::to_string(hotlist->GetSize().x));
        } catch (const std::exception &) {} // The window position is not worth a question at exit.
        event.Skip();
    }
};

class IronMXApp final : public wxApp {
    wxLocale locale;

public:
    bool OnInit() override
    {
        SetAppName("IronMX");
        SetVendorName("Iron Gate Labs");
        wxString catalogs;
        if (wxGetEnv("IRONMX_LOCALE_DIR", &catalogs) && !catalogs.empty())
            wxLocale::AddCatalogLookupPathPrefix(catalogs);
        if (locale.Init(wxLANGUAGE_DEFAULT))
            locale.AddCatalog("ironmx");
        try {
            auto directory = wxStandardPaths::Get().GetUserDataDir();
            bool named = false;
            for (int i = 1; i < argc; i += 2) {
                const wxString option = argv[i], value = i + 1 < argc ? wxString(argv[i + 1]) : wxString();
                if (option == "--profile-dir" && !value.empty()) {
                    directory = value;
                    named = true;
                } else if (option == "--test-network" && !value.empty()) {
                    std::ifstream file(fs::u8path(utf8(value)));
                    if (!file)
                        throw std::runtime_error("The test network could not be read.");
                    TestNetwork::use(TestNetwork::read(file));
                } else {
                    throw std::invalid_argument("Usage: ironmx [--profile-dir FOLDER] [--test-network FILE]");
                }
            }
            if (TestNetwork::current() && !named) // Test names and settings stay out of the real profile.
                throw std::invalid_argument("--test-network needs --profile-dir.");
            const auto profile = fs::u8path(directory.utf8_string());
            ProfileMigration migration;
            if (!named) {
                fs::path review;
                if (const char *home = std::getenv("HOME"))
                    review = fs::path(home) / ".local/share/IronMX-classic-review";
                migration = migrateClassicReview(profile, review);
                if (migration.status == ProfileMigration::Status::Failed)
                    throw std::runtime_error(migration.message);
            }
            const bool fresh = !fs::exists(profile / "state.sqlite3");
            auto *frame = new MainFrame(profile, fresh);
            for (const int signal : {SIGTERM, SIGINT, SIGHUP})
                std::signal(signal, leave);
            frame->Show();
            SetTopWindow(frame);
            if (migration.status == ProfileMigration::Status::Copied || migration.status == ProfileMigration::Status::Conflict)
                frame->CallAfter([frame, text = migration.message] { wxMessageBox(wxString::FromUTF8(text), "IronMX", wxOK | wxICON_INFORMATION, frame); });
            return true;
        } catch (const std::exception &error) {
            wxMessageBox(wxString::FromUTF8(error.what()), _("IronMX could not start"), wxOK | wxICON_ERROR);
            return false;
        }
    }
};

} // namespace

wxIMPLEMENT_APP(IronMXApp);
