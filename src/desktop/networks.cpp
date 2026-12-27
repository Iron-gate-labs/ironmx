#include "pages.h"
#include "ironmx/nap_probe.h"

#include <wx/checkbox.h>
#include <wx/filedlg.h>
#include <wx/msgdlg.h>
#include <wx/notebook.h>
#include <wx/radiobut.h>
#include <wx/secretstore.h>
#include <wx/statbox.h>
#include <wx/stattext.h>
#include <wx/textdlg.h>
#include <wx/translation.h>
#include <wx/weakref.h>
#include <wx/wrapsizer.h>
#include <wx/app.h>

#include <algorithm>
#include <fstream>
#include <thread>

using namespace ironmx;

namespace {

wxString stateName(ConnectionState state)
{
    switch (state) {
    case ConnectionState::Connected: return _("Connected");
    case ConnectionState::Connecting: return _("Connecting");
    case ConnectionState::Failed: return _("Failed");
    case ConnectionState::Offline: return _("Offline");
    }
    return {};
}

int stateInk(ConnectionState state)
{
    return state == ConnectionState::Connected ? Active : state == ConnectionState::Connecting ? Pending :
           state == ConnectionState::Failed ? Stopped : Text;
}

std::string lowercase(std::string text)
{
    for (auto &c : text)
        if (c >= 'A' && c <= 'Z')
            c += 'a' - 'A';
    return text;
}

wxString kilobytes(std::uint64_t bytes) { return wxString::Format("%.1f KB", static_cast<double>(bytes) / 1024.0); }

wxString service(const Client &client, const ServerProfile &entry)
{
    return "IronMX/OpenNap/" + wxString::FromUTF8(client.directory.u8string()) + "/" + display(entry.endpoint.host) + ":" +
           wxString::Format("%u", static_cast<unsigned>(entry.endpoint.port)) + "/" + display(entry.username);
}

} // namespace

NetworksView::NetworksView(wxWindow *parent, Client &owner, Shell &host) : wxPanel(parent), client(owner), shell(host)
{
    auto *outer = new wxBoxSizer(wxVERTICAL);
    SetSizer(outer);
    auto *row = new wxBoxSizer(wxHORIZONTAL);
    peerTab = new ClassicButton(this, _("WinMX Peer Network"), [this] { showPeer(true); });
    napTab = new ClassicButton(this, _("OpenNap Protocol Networks"), [this] { showPeer(false); });
    row->Add(peerTab, 1, wxRIGHT, 2);
    row->Add(napTab, 1);
    outer->Add(row, 0, wxEXPAND | wxALL, 2);

    // WinMX Peer Network.
    peerPage = new wxPanel(this);
    auto *page = new wxBoxSizer(wxVERTICAL);
    peerPage->SetSizer(page);
    auto *bar = new wxBoxSizer(wxHORIZONTAL);
    connectButton = new ClassicButton(peerPage, _("Connect"), [this] {
        if (client.linkWanted())
            client.disconnectWinMx();
        else if (shell.readyToConnect())
            client.connectWinMx();
        refresh();
    });
    connectButton->setWidth(22);
    bar->Add(connectButton);
    bar->AddSpacer(4);
    bar->Add(new ClassicButton(peerPage, _("WinMX Settings..."), [this] { shell.openSettings("winmx"); }));
    bar->AddStretchSpacer();
    stopButton = new ClassicButton(peerPage, _("Stop Everything"), [this] { shell.stopEverything(); });
    stopButton->SetToolTip(_("Ends every connection, channel and transfer at once, closes the incoming port and removes IronMX's port forwarding (Ctrl+Shift+X)"));
    bar->Add(stopButton);
    page->Add(bar, 0, wxEXPAND | wxALL, 4);
    const auto group = [&](const wxString &title) {
        auto *box = new wxStaticBoxSizer(wxVERTICAL, peerPage, title);
        page->Add(box, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 6);
        return box;
    };
    auto *status = group(_("Connection Status"));
    auto *line = new wxBoxSizer(wxHORIZONTAL);
    light = new Light(status->GetStaticBox());
    line->Add(light, 0, wxALL, 6);
    auto *texts = new wxBoxSizer(wxVERTICAL);
    state = label(status->GetStaticBox(), "", true);
    peers = label(status->GetStaticBox(), "");
    portText = label(status->GetStaticBox(), "");
    udpText = label(status->GetStaticBox(), "");
    forwardText = label(status->GetStaticBox(), "");
    texts->Add(state, 0, wxEXPAND | wxBOTTOM, 4);
    texts->Add(peers, 0, wxEXPAND | wxBOTTOM, 4);
    texts->Add(portText, 0, wxEXPAND | wxBOTTOM, 4);
    texts->Add(udpText, 0, wxEXPAND | wxBOTTOM, 4);
    texts->Add(forwardText, 0, wxEXPAND);
    line->Add(texts, 1, wxALIGN_CENTER_VERTICAL | wxALL, 6);
    status->Add(line, 0, wxEXPAND);
    auto *identity = group(_("Network Identity"));
    auto *who = new wxBoxSizer(wxHORIZONTAL);
    who->Add(label(identity->GetStaticBox(), _("Screen Name:")), 0, wxALIGN_CENTER_VERTICAL | wxALL, 6);
    name = label(identity->GetStaticBox(), "", true);
    who->Add(name, 1, wxALIGN_CENTER_VERTICAL);
    who->Add(new ClassicButton(identity->GetStaticBox(), _("Change..."), [this] { shell.openSettings("identity"); }), 0, wxALL, 4);
    identity->Add(who, 0, wxEXPAND);
    auto *type = group(_("Connection Type"));
    primary = new wxRadioButton(type->GetStaticBox(), wxID_ANY, _("Make a primary connection to the network (experimental)."), wxDefaultPosition, wxDefaultSize, wxRB_GROUP);
    secondary = new wxRadioButton(type->GetStaticBox(), wxID_ANY, _("Make a secondary connection to the network."));
    primary->Bind(wxEVT_RADIOBUTTON, [this](wxCommandEvent &) { chooseMode(true); });
    secondary->Bind(wxEVT_RADIOBUTTON, [this](wxCommandEvent &) { chooseMode(false); });
    type->Add(primary, 0, wxLEFT | wxRIGHT | wxTOP, 4);
    type->Add(secondary, 0, wxALL, 4);
    modeText = label(type->GetStaticBox(), "");
    type->Add(modeText, 0, wxEXPAND | wxLEFT | wxBOTTOM, 20);
    // Only there during a primary connection.
    counts = label(peerPage, "");
    page->Add(counts, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 8);
    members = new ClassicList(peerPage, _("Primary connection"), {{_("User"), 190}, {_("Address"), 130}, {_("Connection"), 150}, {_("Files"), 60}, {_("Time"), 90}});
    members->setFlat(true);
    members->remember(client.settings, "cols-primary");
    page->Add(members, 1, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 6);
    counts->Hide();
    members->Hide();
    peerPage->Bind(wxEVT_SIZE, [this](wxSizeEvent &event) {
        shownMode.clear(); // Wrap it again.
        event.Skip();
    });
    outer->Add(peerPage, 1, wxEXPAND);

    // OpenNap.
    napPage = new wxPanel(this);
    auto *nap = new wxBoxSizer(wxVERTICAL);
    napPage->SetSizer(nap);
    auto *tools = new wxWrapSizer(wxHORIZONTAL);
    const auto tool = [&](const wxString &text, std::function<void()> run) {
        tools->Add(new ClassicButton(napPage, text, std::move(run)), 0, wxRIGHT | wxBOTTOM, 2);
    };
    tool(_("Connect"), [this] { connectServer(selected(), true); });
    tool(_("Disconnect"), [this] { client.disconnectServer(selected()); });
    tool(_("Add..."), [this] { editServer(0); });
    tool(_("Edit..."), [this] { if (selected()) editServer(selected()); });
    tool(_("Remove"), [this] { removeServer(); });
    tool(_("Network Directory..."), [this] { directory(); });
    tool(_("Import WSX..."), [this] { exchange(true); });
    tool(_("Export WSX..."), [this] { exchange(false); });
    tool(_("Check Address"), [this] { checkAddress(); });
    nap->Add(tools, 0, wxEXPAND | wxALL, 4);
    auto *split = new wxSplitterWindow(napPage, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxSP_LIVE_UPDATE | wxSP_3DSASH);
    servers = new ClassicList(split, _("OpenNap servers"), {{_("Network"), 170}, {_("Server"), 200}, {_("User Name"), 110},
                                                            {_("Status"), 90}, {_("Statistics"), 280}});
    servers->setFlat(true);
    servers->remember(client.settings, "cols3-servers");
    log = new ChatView(split, _("Server messages"));
    split->SplitHorizontally(servers, log, FromDIP(200));
    split->SetMinimumPaneSize(FromDIP(60));
    split->SetSashGravity(0.5);
    nap->Add(split, 1, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 2);
    servers->onSelect = [this] { renderLog(); };
    servers->onActivate = [this](const std::string &) { connectServer(selected(), true); };
    servers->onMenu = [this] {
        const auto id = selected();
        if (!id)
            return;
        const auto current = client.servers().at(id).state;
        const bool active = current == ConnectionState::Connected || current == ConnectionState::Connecting;
        ActionMenu menu;
        menu.strong(_("Connect"), [this, id] { connectServer(id, true); }, !active);
        menu.action(_("Disconnect"), [this, id] { client.disconnectServer(id); }, active);
        menu.line();
        menu.action(_("Edit..."), [this, id] { editServer(id); }, !active);
        menu.action(_("Remove"), [this] { removeServer(); }, !active);
        menu.line();
        menu.action(_("Copy Information"), [this] { copyToClipboard(servers->copyText()); });
        servers->PopupMenu(&menu);
    };
    outer->Add(napPage, 1, wxEXPAND);
    showPeer(true);
    refresh();
}

void NetworksView::showPeer(bool peer)
{
    peerTab->setActive(peer);
    napTab->setActive(!peer);
    peerPage->Show(peer);
    napPage->Show(!peer);
    Layout();
    if (IsShownOnScreen())
        (peer ? peerTab : napTab)->SetFocus(); // Hiding the page that had the focus would leave the keyboard dead.
}

void NetworksView::chooseMode(bool wanted)
{
    auto choice = client.settings.primary();
    choice.wanted = wanted;
    client.settings.setPrimary(choice);
    if (client.linkWanted() && client.primaryStatus().has_value() != wanted)
        shell.status(_("The new kind of connection is used the next time you connect."));
}

// Which kind of connection there is, and what a primary one does right now.
void NetworksView::showPrimary()
{
    const auto profile = client.settings.wpnProfile();
    const auto problem = Client::primaryProblem(profile);
    const bool wanted = client.settings.primary().wanted;
    const auto now = client.primaryStatus();
    primary->Enable(problem.empty());
    if (primary->GetValue() != (wanted && problem.empty())) {
        primary->SetValue(wanted && problem.empty());
        secondary->SetValue(!wanted || !problem.empty());
    }
    wxString text;
    if (!client.primaryTrouble().empty())
        text = _("IronMX uses a secondary connection now, because a primary one did not work: ") + display(client.primaryTrouble());
    else if (!problem.empty())
        text = _("Primary connection: ") + display(problem);
    else if (wanted)
        text = WpnPrimary::publicLimits() ? wxString::Format(_("Experimental: up to %u links, no secondary users, 16 KB/s. IronMX asks before each connection. The file primary-log.txt in the settings folder keeps a record."), client.settings.primary().limits.checked().links) :
               _("You carry searches and channel lists for other people. This needs a computer that stays on, and open TCP and UDP ports.");
    else
        text = _("You use the network through one primary user. This needs little bandwidth and is the right choice for almost everyone.");
    if (utf8(text) != shownMode) {
        shownMode = utf8(text);
        modeText->SetLabel(text);
        modeText->InvalidateBestSize();
        modeText->Wrap(std::max(FromDIP(200), peerPage->GetClientSize().x - FromDIP(60)));
        peerPage->Layout();
    }
    if (counts->IsShown() != now.has_value()) {
        counts->Show(now.has_value());
        members->Show(now.has_value());
        peerPage->Layout();
    }
    if (!now)
        return;
    const auto limits = client.settings.primary().limits.checked();
    const auto line = wxString::Format(_("Primary users connected: %zu of %u.  Secondary users: %zu of %u.  Known primary users: %u."),
                                       now->links.size(), limits.links, now->guests.size(), limits.secondaries, now->known) +
        (client.settings.primary().guests.only ? wxString::Format(_("  Only listed guests, %llu turned away."), static_cast<unsigned long long>(now->turnedAway)) : wxString()) + "\n" +
        wxString::Format(_("Searches from others: %llu, looked up: %llu, dropped: %llu.  Carried on: %llu messages."),
                         static_cast<unsigned long long>(now->searchesSeen), static_cast<unsigned long long>(now->searchesDone),
                         static_cast<unsigned long long>(now->searchesDropped), static_cast<unsigned long long>(now->framesRelayed)) + "\n" +
        wxString::Format(_("Peer cache lists: %u.  Asked by UDP: %u, answered: %u, full: %u.  Links tried: %u, made: %u, lost: %u."),
                         now->lists, now->asked, now->answered, now->full, now->tried, now->made, now->lost) + "\n" +
        wxString::Format(_("Network traffic: %s received, %s sent.  Your address: %s."), kilobytes(now->bytesIn), kilobytes(now->bytesOut),
                         now->address.empty() ? _("not known yet") : display(now->address));
    if (counts->GetLabel() != line) {
        const bool taller = counts->GetLabel().empty();
        counts->SetLabel(line);
        if (taller)
            peerPage->Layout();
    }
    std::unordered_set<std::string> keep;
    for (const auto &link : now->links) {
        const auto key = "p" + link.address;
        keep.insert(key);
        members->set(key, {_("(primary user)"), display(link.address), link.outgoing ? _("Primary, we called") : _("Primary, called us"), "", duration(link.seconds)});
    }
    for (const auto &guest : now->guests) {
        const auto key = "s" + guest.name;
        keep.insert(key);
        members->set(key, {display(guest.name), display(guest.address), _("Secondary"), wxString::Format("%u", guest.files), duration(guest.seconds)});
    }
    members->retain(keep);
}

std::int64_t NetworksView::selected() const
{
    const auto chosen = servers->selection();
    return chosen.empty() ? 0 : std::strtoll(chosen.front().c_str(), nullptr, 10);
}

void NetworksView::refresh()
{
    tick();
    std::unordered_set<std::string> keep;
    for (auto &[id, server] : client.servers()) {
        const auto key = std::to_string(id);
        keep.insert(key);
        const auto &entry = server.profile;
        servers->set(key, {display(entry.network), display(entry.endpoint.host) + ":" + wxString::Format("%u", static_cast<unsigned>(entry.endpoint.port)),
                           display(entry.username), {stateName(server.state), stateInk(server.state)},
                           server.state == ConnectionState::Connected ? display(server.statistics) : display(server.detail)});
    }
    servers->retain(keep);
    if (servers->selection().empty() && !keep.empty())
        servers->select(servers->keys().empty() ? *keep.begin() : servers->keys().front());
    renderLog();
}

void NetworksView::tick()
{
    const auto set = [](wxStaticText *control, const wxString &text) {
        if (control->GetLabel() != text)
            control->SetLabel(text);
    };
    const auto link = client.link();
    light->set(link == Client::Link::Online ? Light::Ready : link == Client::Link::Working ? Light::Working : Light::Off);
    connectButton->SetLabel(client.linkWanted() ? (link == Client::Link::Online ? _("Disconnect") : _("Cancel")) : _("Connect"));
    set(state, display(client.linkText()));
    const auto profile = client.settings.wpnProfile();
    set(peers, link == Client::Link::Online ? wxString::Format(_("Online for %s."), duration(client.secondsOnline()))
                                            : client.linkWanted() ? _("This can take a minute.") : !client.stopText().empty() ? _("Click Connect when you want to start again.") : _("IronMX does not connect until you ask it to."));
    using Incoming = Client::Incoming;
    using Mapping = PortMapper::State;
    const auto tcp = client.incomingTcp(), udp = client.incomingUdp();
    const auto forwarding = client.forwarding();
    const auto word = [](Incoming value) {
        return value == Incoming::Reachable ? _("reachable") : value == Incoming::Firewalled ? _("firewalled") : _("unverified");
    };
    showPrimary();
    const auto why = !profile.dataPort ? _("Other users cannot connect to you directly.") :
        !client.portProblem().empty() ? display(client.portProblem()) :
        !client.dataPort() ? _("The port opens when you connect.") :
        tcp == Incoming::Reachable ? _("Another user has connected to you.") :
        tcp == Incoming::Unverified ? _("No other user has connected to you yet.") :
        forwarding.outside == PortMapper::Outside::SharedByProvider ? _("Your provider shares one address between customers.") :
        forwarding.outside == PortMapper::Outside::SecondRouter ? _("There is a second router in front of yours.") :
        _("Your router did not open the port.");
    set(portText, _("Incoming TCP: ") + word(tcp) + ". " + why);
    set(udpText, _("Incoming UDP: ") + word(udp) + ". " + (!client.primaryStatus() ? _("A secondary connection does not use it.") :
        udp == Incoming::Reachable ? _("Another user has sent you a packet first.") : client.primaryCutOff() ? _("Nobody gets through. Check the firewall of this computer, then the router.") : _("No other user has sent you a packet first yet.")));
    set(forwardText, _("Automatic port forwarding: ") +
        (!profile.forward || !profile.dataPort ? _("disabled") : !client.dataPort() ? _("disabled until you connect") :
         forwarding.state == Mapping::Active ? _("active") : forwarding.state == Mapping::Searching ? _("asking your router...") :
         forwarding.state == Mapping::Unavailable ? _("unavailable") : _("disabled")));
    const auto assigned = client.assignedName();
    set(name, assigned.empty() ? display(profile.nickname) : display(assigned));
}

void NetworksView::renderLog()
{
    const auto key = std::to_string(selected());
    const auto found = client.servers().find(selected());
    const auto lines = found == client.servers().end() ? 0 : found->second.log.size();
    if (key != shownLog || lines < shownLines) {
        log->clear();
        shownLog = key;
        shownLines = 0;
    }
    for (; shownLines < lines; ++shownLines)
        log->append({{display(found->second.log[shownLines]), ChatInk}});
}

void NetworksView::connectServer(std::int64_t id, bool ask)
{
    const auto found = client.servers().find(id);
    if (found == client.servers().end())
        return;
    const auto &entry = found->second.profile;
    if (found->second.state == ConnectionState::Connected || found->second.state == ConnectionState::Connecting)
        return;
    if (entry.username.empty() || entry.endpoint.encryption != EncryptionPolicy::AllowUnencrypted) {
        if (ask)
            editServer(id);
        return;
    }
    if (!entry.wsxType.empty() && lowercase(entry.wsxType) != "normal") {
        if (ask)
            errorBox(this, _("This kind of WSX entry has no published way to connect. It is kept so that it can be exported again."));
        return;
    }
    if (ask && !shell.readyToConnect())
        return;
    wxString saved;
    bool stored = false, available = false;
#if wxUSE_SECRETSTORE
    auto vault = wxSecretStore::GetDefault();
    available = vault.IsOk();
    wxString account;
    wxSecretValue secret;
    if (available && vault.Load(service(client, entry), account, secret) && account == display(entry.username)) {
        saved = secret.GetAsString();
        stored = true;
    }
#endif
    if (!stored) {
        if (!ask)
            return;
        wxPasswordEntryDialog dialog(this, wxString::Format(_("Password for %s on %s.\nA new name is usually registered with the password you give here."),
                                                            display(entry.username), display(entry.network)), _("OpenNap password"));
        wxCheckBox *remember = nullptr;
        if (available && dialog.GetSizer()) {
            remember = new wxCheckBox(&dialog, wxID_ANY, _("Remember in the system keyring"));
            dialog.GetSizer()->Insert(dialog.GetSizer()->GetItemCount() - 1, remember, 0, wxLEFT | wxRIGHT, 12); // Above the buttons.
            dialog.Fit();
        }
        if (dialog.ShowModal() != wxID_OK)
            return;
        saved = dialog.GetValue();
#if wxUSE_SECRETSTORE
        if (remember && remember->GetValue() && !vault.Save(service(client, entry), display(entry.username), wxSecretValue(saved)))
            errorBox(this, _("The password could not be saved in the system keyring."));
#endif
    }
    if (!client.connectServer(id, legacyWire(utf8(saved))) && ask)
        shell.status(_("That server could not be contacted."));
    refresh();
}

void NetworksView::connectAutomatic()
{
    std::vector<std::int64_t> ids;
    for (const auto &[id, server] : client.servers())
        if (server.profile.autoConnect)
            ids.push_back(id);
    for (const auto id : ids)
        connectServer(id, false);
}

void NetworksView::editServer(std::int64_t id)
{
    ServerProfile entry;
    if (id) {
        const auto &server = client.servers().at(id);
        if (server.state == ConnectionState::Connected || server.state == ConnectionState::Connecting) {
            errorBox(this, _("Disconnect from this server before changing it."));
            return;
        }
        entry = server.profile;
    } else {
        entry.endpoint.port = 8888;
        entry.username = client.settings.wpnProfile().nickname;
    }
    wxDialog dialog(this, wxID_ANY, id ? _("Edit OpenNap Server") : _("Add OpenNap Server"));
    auto *outer = new wxBoxSizer(wxVERTICAL);
    auto *grid = new wxFlexGridSizer(2, 6, 8);
    grid->AddGrowableCol(1);
    const auto field = [&](const wxString &text, const std::string &value) {
        grid->Add(label(&dialog, text), 0, wxALIGN_CENTER_VERTICAL);
        auto *control = new wxTextCtrl(&dialog, wxID_ANY, display(value), wxDefaultPosition, dialog.FromDIP(wxSize(240, -1)));
        control->SetName(text);
        grid->Add(control, 1, wxEXPAND);
        return control;
    };
    auto *network = field(_("Network name"), entry.network);
    auto *host = field(_("Server address"), entry.endpoint.host);
    auto *port = field(_("Port"), std::to_string(entry.endpoint.port));
    auto *user = field(_("User name"), entry.username);
    if (id) { // Contacts and transfers belong to this address and account.
        host->Disable();
        port->Disable();
        user->Enable(entry.username.empty());
    }
    outer->Add(grid, 0, wxEXPAND | wxALL, 10);
    auto *automatic = new wxCheckBox(&dialog, wxID_ANY, _("Connect when IronMX starts (needs a remembered password)"));
    automatic->SetValue(entry.autoConnect);
    outer->Add(automatic, 0, wxLEFT | wxRIGHT | wxBOTTOM, 10);
    auto *large = new wxCheckBox(&dialog, wxID_ANY, _("Announce files of 4 GB and more (most servers would show a wrong size)"));
    large->SetValue(id && Client::largeFiles(client.settings, id));
    outer->Add(large, 0, wxLEFT | wxRIGHT | wxBOTTOM, 10);
    outer->Add(label(&dialog, _("OpenNap has no encryption. The server can read your password, so do not use one that matters elsewhere.")),
               0, wxLEFT | wxRIGHT | wxBOTTOM, 10);
    outer->Add(dialog.CreateButtonSizer(wxOK | wxCANCEL), 0, wxEXPAND | wxALL, 8);
    dialog.SetSizerAndFit(outer);
    network->SetFocus();
    while (dialog.ShowModal() == wxID_OK) {
        unsigned long number = 0;
        entry.network = utf8(network->GetValue());
        entry.endpoint.host = utf8(host->GetValue().Trim(true).Trim(false));
        entry.username = utf8(user->GetValue());
        entry.autoConnect = automatic->GetValue();
        if (entry.network.empty())
            entry.network = entry.endpoint.host;
        entry.endpoint.encryption = EncryptionPolicy::AllowUnencrypted;
        if (!port->GetValue().ToULong(&number) || !number || number > 65535) {
            errorBox(&dialog, _("The port must be a number from 1 to 65535."));
            continue;
        }
        if (!OpenNapSession::validToken(entry.username)) {
            errorBox(&dialog, _("An OpenNap user name has no spaces and only plain letters, digits and symbols."));
            continue;
        }
        entry.endpoint.port = static_cast<std::uint16_t>(number);
        try {
            const auto saved = client.settings.saveServer(entry);
            if (!saved) {
                errorBox(&dialog, _("This server is already in the list with the same user name."));
                continue;
            }
            if (large->GetValue() != Client::largeFiles(client.settings, saved)) {
                client.settings.setDesktopLayout("nap-large-" + std::to_string(saved), large->GetValue() ? "1" : "0");
                client.announceAgain();
            }
            client.reloadServers();
            refresh();
            servers->select(std::to_string(saved));
            return;
        } catch (const std::exception &error) {
            errorBox(&dialog, display(error.what()));
        }
    }
}

void NetworksView::removeServer()
{
    const auto id = selected();
    if (!id)
        return;
    auto &server = client.servers().at(id);
    if (server.state == ConnectionState::Connected || server.state == ConnectionState::Connecting) {
        errorBox(this, _("Disconnect from this server before removing it."));
        return;
    }
    if (!askBox(this, wxString::Format(_("Remove %s from your server list? Its Hotlist names and favorite channels go too."), display(server.profile.network)),
                _("Remove Server")))
        return;
    if (!client.settings.removeServer(id))
        errorBox(this, _("A transfer still belongs to this server. Clear it from Transfers first."));
    client.reloadServers();
    refresh();
}

void NetworksView::checkAddress()
{
    const auto id = selected();
    if (!id)
        return;
    const auto endpoint = client.servers().at(id).profile.endpoint;
    if (endpoint.host.empty())
        return;
    shell.status(wxString::Format(_("Checking %s..."), display(endpoint.host)));
    // The check ends by itself after four seconds.
    std::thread([endpoint, view = wxWeakRef<NetworksView>(this)] {
        const bool local = endpoint.host == "127.0.0.1" || endpoint.host == "localhost";
        const auto result = probeOpenNapTcp(endpoint, local);
        wxTheApp->CallAfter([view, result] { if (view) view->shell.status(display(result.detail)); });
    }).detach();
}

void NetworksView::exchange(bool importing)
{
    wxFileDialog dialog(this, importing ? _("Import WSX") : _("Export WSX"), "", importing ? wxString() : wxString("servers.wsx"),
                        _("Server lists (*.wsx)|*.wsx"), importing ? wxFD_OPEN | wxFD_FILE_MUST_EXIST : wxFD_SAVE | wxFD_OVERWRITE_PROMPT);
    if (dialog.ShowModal() != wxID_OK)
        return;
    const auto file = std::filesystem::u8path(utf8(dialog.GetPath()));
    try {
        if (importing) {
            std::ifstream input(file, std::ios::binary);
            const auto read = readWsx(input);
            unsigned added = 0;
            for (const auto &entry : read.profiles)
                added += client.settings.saveServer(entry) != 0;
            client.reloadServers();
            refresh();
            shell.status(wxString::Format(_("%u servers added, %u already present, %u entries skipped."), added,
                                          static_cast<unsigned>(read.profiles.size()) - added, read.skipped));
        } else {
            std::ofstream output(file, std::ios::binary);
            writeWsx(output, client.settings.servers());
            if (!output.flush())
                throw std::runtime_error("The server list could not be written.");
        }
    } catch (const std::exception &error) {
        errorBox(this, display(error.what()));
    }
}

void NetworksView::directory()
{
    wxDialog dialog(this, wxID_ANY, _("OpenNap Network Directory"), wxDefaultPosition, FromDIP(wxSize(760, 430)), wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER);
    auto *layout = new wxBoxSizer(wxVERTICAL);
    dialog.SetSizer(layout);
    auto *list = new ClassicList(&dialog, _("Network directory"), {{_("Network"), 160}, {_("Server"), 210}, {_("Status"), 110}, {_("Last report"), 100}, {_("Requirements"), 200}});
    auto *tools = new wxBoxSizer(wxHORIZONTAL);
    std::map<std::string, ServerProfile> records;
    ClassicButton *known = nullptr, *old = nullptr;
    bool historical = false;
    const auto fill = [&] {
        list->clear();
        records.clear();
        int index = 0;
        for (const auto &entry : client.settings.openNapDirectory()) {
            const auto details = directoryDetails(entry);
            if ((details.status == "Historical") != historical)
                continue;
            const auto key = std::to_string(index++);
            records.emplace(key, entry);
            const bool saved = std::any_of(client.servers().begin(), client.servers().end(), [&](const auto &item) {
                return lowercase(item.second.profile.endpoint.host) == lowercase(entry.endpoint.host) && item.second.profile.endpoint.port == entry.endpoint.port;
            });
            list->set(key, {display(entry.network), entry.endpoint.host.empty() ? wxString() : display(entry.endpoint.host) + ":" +
                            wxString::Format("%u", static_cast<unsigned>(entry.endpoint.port)),
                            saved ? _("In your list") : display(details.status), display(details.verifiedDate), display(details.requirements)}, saved ? Active : Text);
        }
        known->setActive(!historical);
        old->setActive(historical);
    };
    known = new ClassicButton(&dialog, _("Known Networks"), [&] { historical = false; fill(); });
    old = new ClassicButton(&dialog, _("Historical Archive"), [&] { historical = true; fill(); });
    for (auto *button : {known, old})
        tools->Add(button, 1, wxRIGHT, 2);
    layout->Add(tools, 0, wxEXPAND | wxALL, 4);
    list->sortBy(0, true);
    list->setFlat(true);
    layout->Add(list, 1, wxEXPAND | wxLEFT | wxRIGHT, 4);
    auto *note = label(&dialog, _("Opening this list contacts nobody. Reports are dated and may be old."));
    layout->Add(note, 0, wxALL, 6);
    auto *actions = new wxBoxSizer(wxHORIZONTAL);
    const auto chosen = [&]() -> const ServerProfile * {
        const auto keys = list->selection();
        return keys.empty() ? nullptr : &records.at(keys.front());
    };
    const auto add = [&] {
        const auto *entry = chosen();
        if (!entry || entry->endpoint.host.empty())
            return;
        try {
            auto copy = *entry;
            copy.id = 0;
            note->SetLabel(client.settings.saveServer(copy) ? _("Added to your server list. Use Edit to give a user name.") : _("This server is already in your list."));
            client.reloadServers();
            refresh();
        } catch (const std::exception &error) {
            errorBox(&dialog, display(error.what()));
        }
    };
    list->onActivate = [&](const std::string &) { add(); };
    const auto button = [&](const wxString &text, std::function<void()> run) { actions->Add(new ClassicButton(&dialog, text, std::move(run)), 0, wxRIGHT, 2); };
    button(_("Add To My Servers"), add);
    button(_("Details"), [&] {
        if (const auto *entry = chosen()) {
            const auto details = directoryDetails(*entry);
            wxString text = display(entry->network);
            for (const auto &[title, value] : {std::pair<wxString, std::string>{_("Description"), details.description}, {_("Also known as"), details.aliases},
                 {_("Website"), details.website}, {_("Requirements"), details.requirements}, {_("Last report"), details.verifiedDate}, {_("Source"), details.source}})
                if (!value.empty())
                    text += "\n\n" + title + ": " + display(value);
            wxMessageBox(text, _("Network Details"), wxOK, &dialog);
        }
    });
    button(_("Import..."), [&] {
        wxFileDialog file(&dialog, _("Import a directory"), "", "", "WSX (*.wsx)|*.wsx", wxFD_OPEN | wxFD_FILE_MUST_EXIST);
        if (file.ShowModal() != wxID_OK)
            return;
        try {
            std::ifstream input(std::filesystem::u8path(utf8(file.GetPath())), std::ios::binary);
            client.settings.replaceOpenNapDirectory(input);
            fill();
        } catch (const std::exception &error) { errorBox(&dialog, display(error.what())); }
    });
    button(_("Restore Bundled List"), [&] {
        if (askBox(&dialog, _("Replace the imported directory with the one that came with IronMX? Your own servers are not changed."), _("Restore Bundled List"))) {
            client.settings.restoreOpenNapDirectory();
            fill();
        }
    });
    actions->AddStretchSpacer();
    button(_("Close"), [&] { dialog.EndModal(wxID_CANCEL); });
    layout->Add(actions, 0, wxEXPAND | wxALL, 4);
    dialog.SetEscapeId(wxID_CANCEL);
    try { fill(); }
    catch (const std::exception &error) { errorBox(this, display(error.what())); return; }
    dialog.CentreOnParent();
    dialog.ShowModal();
}
