#include "pages.h"
#include "ironmx/traffic.h"

#include <wx/dcbuffer.h>
#include <wx/choicdlg.h>
#include <wx/spinctrl.h>
#include <wx/translation.h>

#include <algorithm>
#include <cmath>
#include <sstream>

#if defined(IRONMX_GTK3_STYLE) && defined(__WXGTK__)
#include <gtk/gtk.h>
#endif

using namespace ironmx;

void restyleEntry(wxTextCtrl &entry)
{
#if defined(IRONMX_GTK3_STYLE) && defined(__WXGTK__)
    // Fields on the chrome are white. Fields on a data surface follow the scheme.
    static auto *provider = gtk_css_provider_new();
    const auto css = wxString::Format("entry.ironmx-data { background: %s; color: %s; caret-color: %s; }",
                                      ink(Surface).GetAsString(wxC2S_HTML_SYNTAX), ink(ChatInk).GetAsString(wxC2S_HTML_SYNTAX),
                                      ink(ChatInk).GetAsString(wxC2S_HTML_SYNTAX));
    gtk_css_provider_load_from_data(provider, css.utf8_string().c_str(), -1, nullptr);
    auto *context = gtk_widget_get_style_context(static_cast<GtkWidget *>(entry.GetHandle()));
    gtk_style_context_add_class(context, "ironmx-data");
    gtk_style_context_add_provider(context, GTK_STYLE_PROVIDER(provider), GTK_STYLE_PROVIDER_PRIORITY_USER);
#else
    entry.SetBackgroundColour(ink(Surface));
    entry.SetForegroundColour(ink(ChatInk));
#endif
}

wxTextCtrl *dataEntry(wxWindow *parent, const wxString &name, long style)
{
    auto *entry = new wxTextCtrl(parent, wxID_ANY, "", wxDefaultPosition, wxDefaultSize, style);
    entry->SetName(name);
    entry->SetFont(classicFont());
    restyleEntry(*entry);
    return entry;
}

// ---- Hotlist

HotlistDock::HotlistDock(wxWindow *parent, Client &owner, Shell &host) : wxPanel(parent), client(owner), shell(host)
{
    auto *layout = new wxBoxSizer(wxVERTICAL);
    SetSizer(layout);
    auto *button = new ClassicButton(this, _("Hotlist Options"), [this] { options(); });
    layout->Add(button, 0, wxEXPAND | wxALL, 2);
    list = new ClassicList(this, _("Hotlist"), {{_("User"), 170}});
    list->hideHeader();
    list->setFlat(true);
    layout->Add(list, 1, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 2);
    list->onMenu = [this] { menu(); };
    list->onActivate = [this](const std::string &key) {
        const auto found = rows.find(key);
        if (found == rows.end())
            return;
        if (client.settings.desktopLayout("hotlist-browse") == "1")
            shell.browseUser(found->second.peer);
        else
            shell.messageUser(found->second.peer);
    };
    refresh();
}

void HotlistDock::refresh()
{
    rows.clear();
    const auto chosen = list->selection();
    list->clear();
    auto contacts = client.contacts();
    std::stable_sort(contacts.begin(), contacts.end(), [](const Contact &a, const Contact &b) {
        return naturalCompare(display(a.peer.name), display(b.peer.name)) < 0;
    });
    const auto section = [&](const wxString &title, int colour, const std::function<bool(const Contact &)> &belongs, int text) {
        bool heading = false;
        for (const auto &contact : contacts) {
            if (!belongs(contact))
                continue;
            if (!std::exchange(heading, true))
                list->setHeading("h" + utf8(title), title, colour);
            const auto key = "c" + contact.peer.key();
            rows[key] = contact;
            list->set(key, {peerLabel(client, contact.peer) + (contact.peer.winmx() ? "  WinMX" : "")}, text);
        }
    };
    section(_("Temporary"), UserOffline, [](const Contact &c) { return !c.permanent; }, Text);
    section(_("Online"), UserOnline, [](const Contact &c) { return c.permanent && c.online == 1; }, UserOnline);
    section(_("Not checked"), ChatNoteInk, [](const Contact &c) { return c.permanent && c.online < 0; }, ChatNoteInk);
    section(_("Offline"), UserOffline, [](const Contact &c) { return c.permanent && c.online == 0; }, UserOffline);
    for (const auto &key : chosen)
        if (list->contains(key))
            list->select(key, false);
}

void HotlistDock::menu()
{
    const auto keys = list->selection();
    if (keys.empty() || !rows.count(keys.front())) {
        options();
        return;
    }
    const auto contact = rows.at(keys.front());
    const auto &peer = contact.peer;
    ActionMenu menu;
    menu.strong(_("Send Message"), [this, peer] { shell.messageUser(peer); });
    menu.line();
    if (!contact.permanent) {
        menu.action(_("Perm add to list"), [this, peer] { client.addContact(peer, true); });
        menu.line();
    }
    addUserActions(menu, client, shell, peer, {true, false, false, true, true, true});
    menu.line();
    menu.action(_("Remove"), [this, keys] {
        if (keys.size() > 1 && !askBox(this, wxString::Format(_("Remove %zu users from the Hotlist?"), keys.size()), _("Hotlist")))
            return;
        for (const auto &key : keys)
            if (const auto found = rows.find(key); found != rows.end()) {
                const auto who = found->second.peer;
                client.removeContact(who);
            }
    });
    PopupMenu(&menu);
}

void HotlistDock::addUser()
{
    // A name alone is enough on OpenNap. WinMX also needs the address, which
    // comes with a search result, a room or a message.
    std::vector<std::pair<std::int64_t, wxString>> networks;
    for (const auto &[id, server] : client.servers())
        networks.emplace_back(id, display(client.networkName(id)));
    if (networks.empty()) {
        errorBox(this, _("Right-click a user in Search, Chat or Transfers and choose Add To Hotlist.\n\nAdding a user by name only works on OpenNap servers, "
                         "and there are none in your list."), _("Hotlist"));
        return;
    }
    wxArrayString names;
    for (const auto &item : networks)
        names.Add(item.second);
    const int which = networks.size() == 1 ? 0 : wxGetSingleChoiceIndex(_("Which OpenNap server is the user on?\nFor WinMX users, right-click them and choose Add To Hotlist."),
                                                                        _("Add User"), names, this);
    if (which < 0)
        return;
    const auto name = utf8(promptBox(this, wxString::Format(_("User name on %s:"), names[static_cast<std::size_t>(which)]), _("Add User")));
    if (name.empty())
        return;
    if (!OpenNapSession::validToken(name))
        errorBox(this, _("An OpenNap user name has no spaces."));
    else
        client.addContact({networks[static_cast<std::size_t>(which)].first, name, {}}, true);
}

void HotlistDock::options()
{
    ActionMenu menu;
    menu.action(_("Add User..."), [this] { addUser(); });
    menu.line();
    const bool browse = client.settings.desktopLayout("hotlist-browse") == "1";
    menu.choice(_("Browse on Double-Click"), browse, [this, browse] { client.settings.setDesktopLayout("hotlist-browse", browse ? "0" : "1"); });
    menu.action(_("Remove Temporary Users"), [this] {
        for (const auto &contact : client.contacts())
            if (!contact.permanent)
                client.removeContact(contact.peer);
    });
    PopupMenu(&menu);
}

// ---- Bandwidth

class BandwidthView::Graph : public wxWindow {
public:
    Graph(wxWindow *parent, const wxString &title, bool out) : wxWindow(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxBORDER_SUNKEN), outgoing(out)
    {
        SetName(title);
        SetBackgroundStyle(wxBG_STYLE_PAINT);
        SetMinSize(FromDIP(wxSize(200, 90)));
        Bind(wxEVT_PAINT, &Graph::paint, this);
        Bind(wxEVT_SIZE, [this](wxSizeEvent &event) { Refresh(); event.Skip(); });
    }

    void add(Sample sample)
    {
        samples.push_back(sample);
        if (samples.size() > 600)
            samples.pop_front();
        if (IsShownOnScreen())
            Refresh();
    }

private:
    std::deque<Sample> samples;
    bool outgoing;

    void paint(wxPaintEvent &)
    {
        wxAutoBufferedPaintDC dc(this);
        const auto back = ink(Surface);
        dc.SetBackground(wxBrush(back));
        dc.Clear();
        dc.SetFont(classicFont());
        const auto size = GetClientSize();
        const int line = dc.GetCharHeight() + 2, left = FromDIP(70), top = line + 4, width = size.x - left - 6, height = size.y - top - 6;
        if (width < 20 || height < 20)
            return;
        const auto show = std::min<std::size_t>(samples.size(), static_cast<std::size_t>(width / 2));
        double peak = 1024;
        for (auto i = samples.size() - show; i < samples.size(); ++i)
            peak = std::max(peak, samples[i].winmx + samples[i].opennap + samples[i].network);
        peak = std::pow(2, std::ceil(std::log2(peak))); // A steady scale instead of one that moves each second.
        dc.SetPen(wxPen(ink(GraphOther)));
        dc.SetTextForeground(ink(Text));
        for (int i = 0; i <= 4; ++i) {
            const int y = top + height * i / 4;
            dc.DrawLine(left, y, left + width, y);
            const auto text = grouped(static_cast<std::uint64_t>(peak * (4 - i) / 4));
            dc.DrawText(text, left - 5 - dc.GetTextExtent(text).x, std::min(y - line / 2, size.y - line));
        }
        for (int x = left + width - static_cast<int>(samples.size() % 60) * 2; x > left; x -= 120)
            dc.DrawLine(x, top, x, top + height);
        // Stacked bars, two pixels for each second.
        const auto main = outgoing ? GraphUp : GraphDown;
        for (std::size_t i = 0; i < show; ++i) {
            const auto &sample = samples[samples.size() - 1 - i];
            const int x = left + width - 2 * static_cast<int>(i) - 2;
            int y = top + height;
            for (const auto &[value, colour] : {std::pair<double, wxColour>{sample.winmx, ink(main)},
                 {sample.opennap, ink(main).ChangeLightness(theme().inks[Surface].GetLuminance() < 0.4 ? 150 : 65)}, {sample.network, ink(GraphNetwork)}}) {
                const int tall = static_cast<int>(std::lround(value * height / peak));
                if (tall <= 0)
                    continue;
                dc.SetPen(*wxTRANSPARENT_PEN);
                dc.SetBrush(wxBrush(colour));
                dc.DrawRectangle(x, y - tall, 2, tall);
                y -= tall;
            }
        }
        const auto now = samples.empty() ? Sample{} : samples.back();
        int x = 4;
        const auto part = [&](const wxString &text, const wxColour &colour) {
            dc.SetPen(*wxTRANSPARENT_PEN);
            dc.SetBrush(wxBrush(colour));
            dc.DrawRectangle(x, 5, FromDIP(8), FromDIP(8));
            dc.SetTextForeground(ink(Text));
            dc.DrawText(text, x + FromDIP(12), 2);
            x += FromDIP(26) + dc.GetTextExtent(text).x;
        };
        part(wxString::Format(outgoing ? _("WinMX uploads %s") : _("WinMX downloads %s"), grouped(static_cast<std::uint64_t>(now.winmx))), ink(main));
        part(wxString::Format(outgoing ? _("OpenNap uploads %s") : _("OpenNap downloads %s"), grouped(static_cast<std::uint64_t>(now.opennap))),
             ink(main).ChangeLightness(theme().inks[Surface].GetLuminance() < 0.4 ? 150 : 65));
        part(wxString::Format(_("WPN traffic %s"), grouped(static_cast<std::uint64_t>(now.network))), ink(GraphNetwork));
    }
};

BandwidthView::BandwidthView(wxWindow *parent, Client &owner, Shell &host) : wxPanel(parent), client(owner), shell(host)
{
    auto *layout = new wxBoxSizer(wxVERTICAL);
    SetSizer(layout);
    const auto part = [&](const wxString &title, bool outgoing, wxSpinCtrl *&limit) {
        auto *bar = new wxBoxSizer(wxHORIZONTAL);
        bar->Add(label(this, title, true), 1, wxALIGN_CENTER_VERTICAL | wxLEFT, 6);
        bar->Add(label(this, _("Limit file transfers to")), 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 4);
        limit = new wxSpinCtrl(this, wxID_ANY, "0", wxDefaultPosition, FromDIP(wxSize(90, -1)), wxSP_ARROW_KEYS | wxTE_PROCESS_ENTER, 0, 1048576);
        limit->SetName(title);
        bar->Add(limit, 0, wxALIGN_CENTER_VERTICAL);
        bar->Add(label(this, _("KB per second (0 = no limit)")), 0, wxALIGN_CENTER_VERTICAL | wxLEFT | wxRIGHT, 5);
        limit->Bind(wxEVT_SPINCTRL, [this](wxSpinEvent &) { apply(); });
        limit->Bind(wxEVT_TEXT_ENTER, [this](wxCommandEvent &) { apply(); });
        limit->Bind(wxEVT_KILL_FOCUS, [this](wxFocusEvent &event) { CallAfter([this] { apply(); }); event.Skip(); });
        layout->Add(bar, 0, wxEXPAND | wxALL, 3);
        auto *graph = new Graph(this, title, outgoing);
        layout->Add(graph, 1, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 3);
        return graph;
    };
    in = part(_("Incoming"), false, down);
    out = part(_("Outgoing"), true, up);
    layout->Add(label(this, _("Bytes per second, measured each second. Only traffic IronMX has really moved is drawn.")), 0, wxLEFT | wxBOTTOM, 6);
    reload();
}

void BandwidthView::reload()
{
    const auto preferences = client.settings.transferPreferences();
    down->SetValue(static_cast<int>(preferences.downKiB));
    up->SetValue(static_cast<int>(preferences.upKiB));
}

void BandwidthView::apply()
{
    auto preferences = client.settings.transferPreferences();
    const auto next = std::pair(static_cast<unsigned>(down->GetValue()), static_cast<unsigned>(up->GetValue()));
    if (next == std::pair(preferences.downKiB, preferences.upKiB))
        return;
    std::tie(preferences.downKiB, preferences.upKiB) = next;
    try {
        client.settings.setTransferPreferences(preferences);
        client.reload();
    } catch (const std::exception &error) {
        errorBox(this, display(error.what()));
    }
}

void BandwidthView::tick()
{
    const auto now = trafficTotals();
    const auto moved = [&](Traffic kind) { return static_cast<double>(now[static_cast<std::size_t>(kind)] - last[static_cast<std::size_t>(kind)]); };
    if (primed) {
        in->add({moved(Traffic::WinMxDownload), moved(Traffic::OpenNapDownload), moved(Traffic::WinMxNetworkIn)});
        out->add({moved(Traffic::WinMxUpload), moved(Traffic::OpenNapUpload), moved(Traffic::WinMxNetworkOut)});
    }
    last = now;
    primed = true;
}

// ---- Ignored users

IgnoredWindow::IgnoredWindow(wxWindow *parent, Client &owner, Shell &)
    : wxDialog(parent, wxID_ANY, _("Ignored Users"), wxDefaultPosition, parent->FromDIP(wxSize(360, 260)), wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER), client(owner)
{
    auto *layout = new wxBoxSizer(wxVERTICAL);
    SetSizer(layout);
    auto *bar = new wxBoxSizer(wxHORIZONTAL);
    const auto button = [&](const wxString &text, std::function<void()> run) {
        auto *item = new ClassicButton(this, text, std::move(run));
        bar->Add(item, 1);
        return item;
    };
    button(_("Add"), [this] {
        const auto name = utf8(promptBox(this, _("Full user name, for example Someone_12345:"), _("Ignore User")));
        if (!name.empty())
            client.setIgnored({0, name, {}}, true);
    });
    whois = button(_("Whois"), [this] {
        for (const auto &key : list->selection())
            client.whois(rows.at(key).peer);
    });
    removeButton = button(_("Remove"), [this] { remove(); });
    layout->Add(bar, 0, wxEXPAND | wxALL, 2);
    list = new ClassicList(this, _("Ignored users"), {{_("User"), 200}, {_("Network"), 130}});
    list->setFlat(true);
    layout->Add(list, 1, wxEXPAND | wxLEFT | wxRIGHT, 2);
    count = label(this, "");
    layout->Add(count, 0, wxEXPAND | wxALL, 4);
    list->onSelect = [this] {
        const auto chosen = list->selection();
        removeButton->Enable(!chosen.empty());
        whois->Enable(std::any_of(chosen.begin(), chosen.end(), [this](const auto &key) { return rows.at(key).peer.reachable(); }));
    };
    list->onMenu = [this] {
        const auto chosen = list->selection();
        if (chosen.empty())
            return;
        ActionMenu menu;
        menu.action(_("Whois"), [this, peer = rows.at(chosen.front()).peer] { client.whois(peer); }, rows.at(chosen.front()).peer.reachable());
        menu.action(_("Remove"), [this] { remove(); });
        menu.line();
        menu.action(_("Copy Information"), [this] { copyToClipboard(list->copyText()); });
        list->PopupMenu(&menu);
    };
    SetEscapeId(wxID_CANCEL);
    Bind(wxEVT_CLOSE_WINDOW, [this](wxCloseEvent &) { Hide(); });
    Bind(wxEVT_CHAR_HOOK, [this](wxKeyEvent &event) { if (event.GetKeyCode() == WXK_ESCAPE) Hide(); else event.Skip(); });
    refresh();
}

void IgnoredWindow::refresh()
{
    rows.clear();
    std::unordered_set<std::string> keep;
    for (const auto &item : client.ignoredUsers()) {
        const auto key = item.scope + "|" + item.name;
        rows[key] = item;
        keep.insert(key);
        list->set(key, {display(item.name), display(client.networkName(item.peer.server)) + (item.peer.id.empty() ? wxString() : "  " + display(item.peer.id))});
    }
    list->retain(keep);
    count->SetLabel(wxString::Format(_("%zu users in list"), rows.size()));
    list->onSelect();
}

void IgnoredWindow::remove()
{
    for (const auto &key : list->selection()) {
        const auto item = rows.at(key);
        client.settings.setChatIgnored(item.scope, item.name, false);
        client.setIgnored(item.peer, false);
    }
    refresh();
}
