#include "setup.h"
#include "ironmx/data_port.h"

#include <wx/utils.h>
#include <wx/checkbox.h>
#include <wx/clrpicker.h>
#include <wx/colordlg.h>
#include <wx/dcbuffer.h>
#include <wx/dirdlg.h>
#include <wx/filedlg.h>
#include <wx/listbox.h>
#include <wx/msgdlg.h>
#include <wx/radiobut.h>
#include <wx/scrolwin.h>
#include <wx/spinctrl.h>
#include <wx/statbox.h>
#include <wx/statline.h>
#include <wx/stattext.h>
#include <wx/translation.h>
#include <wx/treectrl.h>

#include <algorithm>
#include <fstream>
#include <sstream>

using namespace ironmx;
namespace fs = std::filesystem;

Setup Setup::load(const Client &client)
{
    Setup draft;
    const auto &settings = client.settings;
    const auto preferences = settings.load();
    draft.profile = settings.wpnProfile();
    draft.transfers = settings.transferPreferences();
    draft.primary = settings.primary();
    draft.incoming = settings.desktopLayout("download-directory");
    draft.shares = settings.sharedFolderRules();
    draft.sharing = client.sharing();
    draft.announce = Client::announceLimits(settings);
    draft.appearance = preferences.appearance;
    draft.colours = savedTheme(settings);
    draft.connectOnStart = settings.desktopLayout("connect-on-start") == "1";
    draft.chatHistory = preferences.chatHistory;
    draft.confirmExit = settings.desktopLayout("confirm-exit") != "0";
    return draft;
}

void Setup::save(Client &client) const
{
    auto &settings = client.settings;
    settings.atomically([&] {
        settings.setWpnProfile(profile);
        settings.setTransferPreferences(transfers);
        settings.setPrimary(primary);
        settings.setDesktopLayout("download-directory", incoming);
        for (const auto &old : settings.sharedFolderRules())
            if (std::none_of(shares.begin(), shares.end(), [&](const auto &rule) { return rule.path == old.path; }))
                settings.setSharedFolder(old.path, false);
        for (const auto &rule : shares) {
            const auto known = settings.sharedFolders();
            if (std::find(known.begin(), known.end(), rule.path) == known.end())
                settings.setSharedFolder(rule.path, true);
            settings.setSharedFolderRule(rule);
        }
        settings.setDesktopLayout("announce-winmx", std::to_string(announce.winmx));
        settings.setDesktopLayout("announce-opennap", std::to_string(announce.opennap));
        settings.setAppearance(appearance);
        if (appearance == Appearance::Custom)
            settings.setDesktopLayout("colour-scheme", writeTheme(colours));
        settings.setDesktopLayout("connect-on-start", connectOnStart ? "1" : "0");
        settings.setDesktopLayout("confirm-exit", confirmExit ? "1" : "0");
        settings.setChatHistory(chatHistory);
    });
    client.reload();
    if (sharing != client.sharing())
        client.setSharing(sharing);
}

namespace {

// Text that wraps to the width of its page.
class Words : public wxStaticText {
public:
    Words(wxWindow *parent, const wxString &value, int width, bool bold = false) : wxStaticText(parent, wxID_ANY, value)
    {
        SetFont(classicFont(bold));
        Wrap(parent->FromDIP(width));
    }
};

constexpr int pageWidth = 330;

wxStaticBoxSizer *group(SetupPage &page, const wxString &title)
{
    auto *box = new wxStaticBoxSizer(wxVERTICAL, &page, title);
    page.GetSizer()->Add(box, 0, wxEXPAND | wxBOTTOM, 8);
    return box;
}

wxSpinCtrl *number(wxWindow *parent, wxSizer *sizer, const wxString &text, int low, int high, const wxString &after = {})
{
    auto *row = new wxBoxSizer(wxHORIZONTAL);
    row->Add(label(parent, text), 1, wxALIGN_CENTER_VERTICAL | wxRIGHT, 6);
    auto *control = new wxSpinCtrl(parent, wxID_ANY, "", wxDefaultPosition, parent->FromDIP(wxSize(80, -1)), wxSP_ARROW_KEYS, low, high, low);
    control->SetName(text);
    row->Add(control);
    if (!after.empty())
        row->Add(label(parent, after), 0, wxALIGN_CENTER_VERTICAL | wxLEFT, 6);
    sizer->Add(row, 0, wxEXPAND | wxALL, 3);
    return control;
}

class Identity : public SetupPage {
public:
    explicit Identity(wxWindow *parent) : SetupPage(parent)
    {
        SetSizer(new wxBoxSizer(wxVERTICAL));
        auto *box = group(*this, _("Network Identity"));
        auto *owner = box->GetStaticBox();
        auto *row = new wxBoxSizer(wxHORIZONTAL);
        row->Add(label(owner, _("User name:")), 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 6);
        name = new wxTextCtrl(owner, wxID_ANY);
        name->SetName(_("User name"));
        name->SetMaxLength(40);
        row->Add(name, 1);
        box->Add(row, 0, wxEXPAND | wxALL, 6);
        shown = label(owner, "");
        box->Add(shown, 0, wxALL, 6);
        name->Bind(wxEVT_TEXT, [this](wxCommandEvent &) { preview(); });
        GetSizer()->Add(new Words(this, _("Other people see this name in chat, in search results and next to transfers. WinMX names end in three digits. If you "
                                          "do not type them, IronMX picks some. When you connect, the network adds an underscore and five more, so two people can "
                                          "choose the same name.\n\n"
                                          "Use letters, digits and symbols. Spaces are not allowed. You can change the name later, and a change takes "
                                          "effect the next time you connect."), pageWidth));
    }
    void load(const Setup &setup) override
    {
        // The placeholder of a new profile is not a name anybody chose.
        name->SetValue(setup.profile.nickname == WpnProfilePreferences{}.nickname ? wxString() : display(setup.profile.nickname));
        preview();
    }
    bool accept(Setup &setup, wxString &problem) override
    {
        const auto value = utf8(name->GetValue());
        if (value.size() < 2 || value.size() > 40 || (hasDigits(value) && value.size() < 5) || !OpenNapSession::validToken(value)) {
            problem = _("Choose a user name of 2 to 40 letters, digits or symbols, without spaces.");
            name->SetFocus();
            return false;
        }
        setup.profile.nickname = full(value);
        return true;
    }
private:
    wxTextCtrl *name;
    wxStaticText *shown;
    const std::string digits = randomDigits();
    std::string full(const std::string &value) const { return hasDigits(value) ? value : value + digits; }
    void preview()
    {
        const auto value = name->GetValue();
        shown->SetLabel(value.empty() ? _("Others will see: (choose a name)") : wxString::Format(_("Others will see: %s_12345"), display(full(utf8(value)))));
    }
};

class Internet : public SetupPage {
public:
    explicit Internet(wxWindow *parent) : SetupPage(parent)
    {
        SetSizer(new wxBoxSizer(wxVERTICAL));
        auto *box = group(*this, _("Connection Type"));
        auto *grid = new wxFlexGridSizer(6, 2, 2, 24);
        for (int column = 0; column < 6; ++column)
            for (const int index : {column, column + 6}) {
                if (index > 10) {
                    grid->AddSpacer(1);
                    continue;
                }
                choices[static_cast<std::size_t>(index)] = new wxRadioButton(box->GetStaticBox(), wxID_ANY, wxString::FromUTF8(lineChoices[index]),
                    wxDefaultPosition, wxDefaultSize, index == 0 ? wxRB_GROUP : 0);
                grid->Add(choices[static_cast<std::size_t>(index)]);
            }
        for (std::size_t index = 0; index < choices.size(); ++index) // One group, whatever the creation order was.
            choices[index]->Bind(wxEVT_RADIOBUTTON, [this, index](wxCommandEvent &) {
                for (std::size_t other = 0; other < choices.size(); ++other)
                    if (other != index)
                        choices[other]->SetValue(false);
                line = static_cast<int>(index);
            });
        box->Add(grid, 0, wxALL, 8);
        GetSizer()->Add(new Words(this, _("Other people see this next to your files. It does not change how fast IronMX sends or receives. "
                                          "Use File Transfers and Bandwidth for that."), pageWidth));
    }
    void load(const Setup &setup) override
    {
        line = setup.profile.lineType;
        choices[static_cast<std::size_t>(line)]->SetValue(true);
    }
    bool accept(Setup &setup, wxString &) override { setup.profile.lineType = static_cast<std::uint16_t>(line); return true; }
private:
    std::array<wxRadioButton *, 11> choices{};
    int line = 0;
};

class IncomingTcp : public SetupPage {
public:
    IncomingTcp(wxWindow *parent, Client &owner) : SetupPage(parent), client(owner)
    {
        SetSizer(new wxBoxSizer(wxVERTICAL));
        auto *box = group(*this, _("Incoming TCP Connections"));
        auto *panel = box->GetStaticBox();
        const auto choice = [&](const wxString &text, long style = 0) {
            auto *button = new wxRadioButton(panel, wxID_ANY, text, wxDefaultPosition, wxDefaultSize, style);
            box->Add(button, 0, wxALL, 3);
            button->Bind(wxEVT_RADIOBUTTON, [this](wxCommandEvent &) { enable(); });
            return button;
        };
        automatic = choice(_("Open the port on my router automatically"), wxRB_GROUP);
        open = choice(_("I opened the port myself, or I have no router"));
        closed = choice(_("I am behind a firewall and cannot open a port"));
        auto *row = new wxBoxSizer(wxHORIZONTAL);
        row->Add(label(panel, _("TCP port:")), 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 6);
        port = new wxSpinCtrl(panel, wxID_ANY, "", wxDefaultPosition, FromDIP(wxSize(90, -1)), wxSP_ARROW_KEYS, 1024, 65535, 6699);
        port->SetName(_("TCP port"));
        row->Add(port, 0, wxRIGHT, 6);
        test = new ClassicButton(panel, _("Check On This Computer"), [this] { check(); });
        row->Add(test, 0, wxEXPAND);
        box->Add(row, 0, wxALL, 4);
        result = new Words(panel, " ", pageWidth - 20);
        box->Add(result, 0, wxEXPAND | wxALL, 6);
        GetSizer()->Add(new Words(this, _("One port serves WinMX and OpenNap transfers. With the first option, IronMX asks your router to forward this port "
                                          "when you connect. It removes only its own entry when you close it.\n\n"
                                          "An open port is no proof that others can reach you. The Networks page shows \"reachable\" once another user has "
                                          "connected.\n\n"
                                          "Behind a firewall you can still download, but not from people who are also behind one."), pageWidth));
    }
    void load(const Setup &setup) override
    {
        (!setup.profile.dataPort ? closed : setup.profile.forward ? automatic : open)->SetValue(true);
        port->SetValue(setup.profile.dataPort ? setup.profile.dataPort : 6699);
        enable();
        details();
    }
    bool accept(Setup &setup, wxString &) override
    {
        setup.profile.dataPort = closed->GetValue() ? 0 : static_cast<std::uint16_t>(port->GetValue());
        setup.profile.forward = automatic->GetValue();
        return true;
    }
private:
    Client &client;
    wxRadioButton *automatic, *open, *closed;
    wxSpinCtrl *port;
    ClassicButton *test;
    wxStaticText *result;
    void enable()
    {
        port->Enable(!closed->GetValue());
        test->Enable(!closed->GetValue());
        say("");
    }
    void say(const wxString &text)
    {
        result->SetLabel(text.empty() ? wxString(" ") : text);
        result->Wrap(FromDIP(pageWidth - 20));
        Layout();
    }
    // What the router said, for people who want to know.
    void details()
    {
        const auto now = client.forwarding();
        if (now.state == PortMapper::State::Active) {
            auto text = wxString::Format(_("Router %s, %s: TCP port %u is open"), display(now.router), display(now.method), static_cast<unsigned>(now.tcp));
            if (now.udp)
                text += wxString::Format(_(", UDP port %u too"), static_cast<unsigned>(now.udp));
            text += now.address.empty() ? _(". It did not tell its outside address.") : wxString::Format(_(". Its outside address is %s."), display(now.address));
            if (now.outside == PortMapper::Outside::SecondRouter)
                text += _(" That is a private address, so a second router is in front of it. Forward the port there too.");
            if (now.outside == PortMapper::Outside::SharedByProvider)
                text += _(" Your provider shares its public address between customers, so others cannot connect to you.");
            say(text + (now.detail.empty() ? wxString() : " " + display(now.detail)));
        } else if (now.state == PortMapper::State::Unavailable) {
            say(display(now.detail) + (now.direct ? wxString() : _(" You can forward the port in the settings of your router instead.")));
        } else if (now.state == PortMapper::State::Searching) {
            say(_("IronMX is asking your router now."));
        }
    }
    void check()
    {
        const auto value = static_cast<std::uint16_t>(port->GetValue());
        std::string problem;
        if (client.dataPort() && client.dataPort()->port() == value)
            say(_("IronMX is listening on this port now."));
        else if (DataPort::available(value, problem))
            say(_("This port is free on this computer. Your router or firewall was not tested."));
        else
            say(_("This port cannot be used: ") + display(problem));
    }
};

class IncomingUdp : public SetupPage {
public:
    explicit IncomingUdp(wxWindow *parent) : SetupPage(parent)
    {
        SetSizer(new wxBoxSizer(wxVERTICAL));
        auto *box = group(*this, _("In/Out UDP Packets"));
        auto *panel = box->GetStaticBox();
        auto *row = new wxBoxSizer(wxHORIZONTAL);
        row->Add(label(panel, _("UDP port:")), 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 6);
        port = new wxSpinCtrl(panel, wxID_ANY, "", wxDefaultPosition, FromDIP(wxSize(90, -1)), wxSP_ARROW_KEYS, 1024, 65535, 6257);
        port->SetName(_("UDP port"));
        row->Add(port);
        box->Add(row, 0, wxALL, 4);
        forward = new wxCheckBox(panel, wxID_ANY, _("Open this port on my router too"));
        box->Add(forward, 0, wxALL, 4);
        note = new Words(panel, " ", pageWidth - 20);
        box->Add(note, 0, wxEXPAND | wxALL, 6);
        GetSizer()->Add(new Words(this, _("You can leave this page as it is. Only primary connections use UDP, usually on port 6257. A secondary "
                                          "connection uses TCP only.\n\nWhether others can reach this port shows on the Networks page during a primary connection, once "
                                          "somebody has sent a packet to it."), pageWidth));
    }
    void load(const Setup &setup) override
    {
        port->SetValue(setup.profile.udpPort);
        const bool automatic = setup.profile.forward && setup.profile.dataPort;
        forward->SetValue(automatic && setup.profile.forwardUdp);
        forward->Enable(automatic);
        note->SetLabel(automatic ? wxString(" ") : _("IronMX only opens it if you chose to open the TCP port automatically."));
        note->Wrap(FromDIP(pageWidth - 20));
    }
    bool accept(Setup &setup, wxString &) override
    {
        setup.profile.udpPort = static_cast<std::uint16_t>(port->GetValue());
        setup.profile.forwardUdp = forward->GetValue();
        return true;
    }
private:
    wxSpinCtrl *port;
    wxCheckBox *forward;
    wxStaticText *note;
};

class Mode : public SetupPage {
public:
    explicit Mode(wxWindow *parent) : SetupPage(parent)
    {
        SetSizer(new wxBoxSizer(wxVERTICAL));
        auto *box = group(*this, _("Connection Type"));
        auto *panel = box->GetStaticBox();
        primary = new wxRadioButton(panel, wxID_ANY, _("Make a primary connection to the network (experimental)."), wxDefaultPosition, wxDefaultSize, wxRB_GROUP);
        box->Add(primary, 0, wxALL, 4);
        const auto explain = [&](const wxString &text) {
            box->Add(new Words(panel, text, pageWidth - 40), 0, wxLEFT, 22);
            box->AddSpacer(FromDIP(6));
        };
        explain(_("You carry searches and channel lists for other people. This needs a fast connection and a computer that stays on."));
        secondary = new wxRadioButton(panel, wxID_ANY, _("Make a secondary connection to the network."));
        box->Add(secondary, 0, wxALL, 4);
        explain(_("You use the network through one primary user. Everything works, and it is the right choice for almost everyone."));
        auto *ready = group(*this, _("Is this computer ready for a primary connection?"));
        checks = new Words(ready->GetStaticBox(), " ", pageWidth - 20);
        ready->Add(checks, 0, wxEXPAND | wxALL, 6);
        GetSizer()->Add(new Words(this, _("If a primary connection does not work out, IronMX says why and uses a secondary one."), pageWidth));
    }
    void load(const Setup &setup) override
    {
        const auto &profile = setup.profile;
        const auto problem = Client::primaryProblem(profile);
        primary->Enable(problem.empty());
        const bool on = setup.primary.wanted && problem.empty();
        primary->SetValue(on);
        secondary->SetValue(!on);
        wxString text;
        const auto line = [&](const wxString &title, const wxString &value) { text += (text.empty() ? "" : "\n") + title + " " + value; };
        line(_("TCP port:"), !profile.dataPort ? _("closed. Choose one under Incoming TCP Connections.") :
             wxString::Format(profile.forward ? _("%u, opened on your router") : _("%u, opened by you"), static_cast<unsigned>(profile.dataPort)));
        std::string trouble;
        line(_("UDP port:"), wxString::Format("%u, ", static_cast<unsigned>(profile.udpPort)) +
             (!DataPort::available(profile.udpPort, trouble, true) ? _("in use on this computer now") :
              !profile.forward ? _("opened by you") : profile.forwardUdp ? _("opened on your router") : _("not opened on your router. See In/Out UDP Packets.")));
        line(_("Speed:"), wxString::FromUTF8(lineChoices[profile.lineType]) + (profile.lineType && profile.lineType < 7 ? _(", probably too slow") : wxString()));
        if (!problem.empty())
            text += "\n\n" + display(problem);
        checks->SetLabel(text);
        checks->Wrap(FromDIP(pageWidth - 20));
        Layout();
    }
    bool accept(Setup &setup, wxString &) override
    {
        if (primary->IsEnabled()) // Otherwise an earlier wish stays as it is.
            setup.primary.wanted = primary->GetValue();
        return true;
    }
private:
    wxRadioButton *primary, *secondary;
    wxStaticText *checks;
};

class Capacity : public SetupPage {
public:
    explicit Capacity(wxWindow *parent) : SetupPage(parent)
    {
        SetSizer(new wxBoxSizer(wxVERTICAL));
        auto *box = group(*this, _("Limits of a Primary Connection"));
        auto *panel = box->GetStaticBox();
        const auto most = PrimaryLimits{16, 50, 1024}.checked(); // Less on the public network.
        links = number(panel, box, _("Connected primary users:"), 4, static_cast<int>(most.links));
        guests = number(panel, box, _("Secondary users:"), 0, static_cast<int>(most.secondaries));
        rate = number(panel, box, _("Bandwidth in each direction:"), 8, static_cast<int>(most.kibPerSecond), _("KB/s"));
        searches = number(panel, box, _("Searches looked up:"), 1, 500, _("each second"));
        memory = number(panel, box, _("Memory for lists:"), 16, 512, _("MB"));
        pending = number(panel, box, _("Waiting requests:"), 32, 1024);
        timeout = number(panel, box, _("Time to set up a connection:"), 5, 60, _("seconds"));
        only = new wxCheckBox(panel, wxID_ANY, _("Only these secondary users, one in each line:"));
        box->Add(only, 0, wxALL, 3);
        list = new wxTextCtrl(panel, wxID_ANY, "", wxDefaultPosition, FromDIP(wxSize(-1, 52)), wxTE_MULTILINE | wxTE_DONTWRAP);
        list->SetName(_("Secondary users who may connect"));
        box->Add(list, 0, wxEXPAND | wxALL, 3);
        only->Bind(wxEVT_CHECKBOX, [this](wxCommandEvent &) { list->Enable(only->GetValue()); });
        GetSizer()->Add(new Words(this, _("Addresses, networks such as 192.0.2.0/28, or user names. A name is no proof: anybody who knows it can use it.\n\n"
                                          "Changes take effect at once. File transfers have limits of their own."), pageWidth));
    }
    void load(const Setup &setup) override
    {
        const auto &limits = setup.primary.limits;
        links->SetValue(static_cast<int>(limits.links));
        guests->SetValue(static_cast<int>(limits.secondaries));
        rate->SetValue(static_cast<int>(limits.kibPerSecond));
        searches->SetValue(static_cast<int>(limits.searches));
        memory->SetValue(static_cast<int>(limits.memoryMiB));
        pending->SetValue(static_cast<int>(limits.pending));
        timeout->SetValue(static_cast<int>(limits.timeout));
        only->SetValue(setup.primary.guests.only);
        list->Enable(only->GetValue());
        std::string names;
        for (const auto &entry : setup.primary.guests.allowed)
            names += entry + "\n";
        list->ChangeValue(display(names));
    }
    bool accept(Setup &setup, wxString &problem) override
    {
        PrimaryGuests chosen{only->GetValue(), {}};
        try {
            chosen.allowed = PrimaryGuests::read(utf8(list->GetValue()));
        } catch (const std::exception &error) {
            problem = display(error.what());
            return false;
        }
        setup.primary.guests = std::move(chosen);
        const auto value = [](wxSpinCtrl *control) { return static_cast<unsigned>(control->GetValue()); };
        setup.primary.limits = PrimaryLimits{value(links), value(guests), value(rate), value(searches), value(memory), value(pending), value(timeout)}.checked();
        return true;
    }
private:
    wxSpinCtrl *links, *guests, *rate, *searches, *memory, *pending, *timeout;
    wxCheckBox *only;
    wxTextCtrl *list;
};

class Folder : public SetupPage {
public:
    explicit Folder(wxWindow *parent, bool wizard) : SetupPage(parent), required(wizard)
    {
        SetSizer(new wxBoxSizer(wxVERTICAL));
        auto *box = group(*this, _("Incoming Files Folder"));
        auto *panel = box->GetStaticBox();
        auto *row = new wxBoxSizer(wxHORIZONTAL);
        path = new wxTextCtrl(panel, wxID_ANY);
        path->SetName(_("Incoming files folder"));
        row->Add(path, 1, wxALIGN_CENTER_VERTICAL | wxRIGHT, 4);
        row->Add(new ClassicButton(panel, _("Browse..."), [this] {
            wxDirDialog dialog(this, _("Choose a folder for incoming files"), path->GetValue(), wxDD_DEFAULT_STYLE);
            if (dialog.ShowModal() == wxID_OK)
                path->SetValue(dialog.GetPath());
        }), 0, wxEXPAND);
        box->Add(row, 0, wxEXPAND | wxALL, 6);
        GetSizer()->Add(new Words(this, _("Downloads are saved here. Incomplete files stay next to it until they are whole. The folder is not shared unless you "
                                          "add it to your shared folders."), pageWidth));
    }
    void load(const Setup &setup) override
    {
        path->SetValue(wxString::FromUTF8(setup.incoming));
        if (setup.incoming.empty() && required)
            if (const char *home = std::getenv("HOME"))
                path->SetValue(wxString::FromUTF8((fs::path(home) / "Downloads" / "IronMX").u8string()));
        path->SetInsertionPointEnd();
    }
    bool accept(Setup &setup, wxString &problem) override
    {
        const auto text = utf8(path->GetValue());
        if (text.empty() && !required) {
            setup.incoming.clear();
            return true;
        }
        const auto folder = fs::u8path(text);
        std::error_code error;
        if (!folder.is_absolute()) {
            problem = _("Give the whole path of a folder.");
            return false;
        }
        if (!fs::exists(folder, error)) {
            if (!askBox(this, wxString::Format(_("The folder does not exist yet:\n%s\n\nCreate it?"), path->GetValue()), _("Incoming Files Folder"))) {
                problem = " ";
                return false;
            }
            fs::create_directories(folder, error);
        }
        if (error || !fs::is_directory(folder, error)) {
            problem = _("That folder cannot be used.");
            return false;
        }
        // Writing is the only reliable test of write access.
        const auto probe = folder / ".ironmx-write-test";
        const bool existed = fs::exists(fs::symlink_status(probe, error));
        bool writable = existed;
        if (!existed) {
            { std::ofstream file(probe); writable = static_cast<bool>(file << "x"); }
            fs::remove(probe, error);
        }
        if (!writable) {
            problem = _("IronMX cannot write to that folder.");
            return false;
        }
        setup.incoming = folder.u8string();
        return true;
    }
private:
    bool required;
    wxTextCtrl *path;
};

class Shares : public SetupPage {
public:
    explicit Shares(wxWindow *parent) : SetupPage(parent)
    {
        SetSizer(new wxBoxSizer(wxVERTICAL));
        auto *box = group(*this, _("Shared Folders"));
        auto *panel = box->GetStaticBox();
        list = new wxListBox(panel, wxID_ANY, wxDefaultPosition, FromDIP(wxSize(pageWidth - 20, 80)), 0, nullptr, wxLB_SINGLE | wxLB_HSCROLL);
        list->SetName(_("Shared folders"));
        box->Add(list, 1, wxEXPAND | wxALL, 4);
        auto *row = new wxBoxSizer(wxHORIZONTAL);
        row->Add(new ClassicButton(panel, _("Add Folder..."), [this] { add(); }), 1, wxRIGHT, 4);
        row->Add(new ClassicButton(panel, _("Remove"), [this] {
            const auto at = list->GetSelection();
            if (at != wxNOT_FOUND) {
                rules.erase(rules.begin() + at);
                show();
            }
        }), 1, wxRIGHT, 4);
        row->Add(new ClassicButton(panel, _("File Types..."), [this] {
            const auto at = list->GetSelection();
            if (at != wxNOT_FOUND && chooseFileTypes(this, rules[static_cast<std::size_t>(at)].extensions))
                show();
        }), 1);
        box->Add(row, 0, wxEXPAND | wxALL, 4);
        consent = new wxCheckBox(panel, wxID_ANY, _("Share these folders when I am connected"));
        box->Add(consent, 0, wxALL, 4);
        auto *most = group(*this, _("Files Announced to the Networks"));
        winmx = number(most->GetStaticBox(), most, _("Most files on WinMX, secondary connection"), 0, static_cast<int>(maxAnnounced));
        opennap = number(most->GetStaticBox(), most, _("Most files on each OpenNap server"), 0, static_cast<int>(maxAnnounced));
        most->Add(new Words(most->GetStaticBox(), _("Your folders may hold any number of files. Old primary users and servers keep only a few thousand for one user. "
                                                    "As a primary user you answer for all of your files yourself."), pageWidth - 20), 0, wxALL, 3);
        GetSizer()->Add(new Words(this, _("Nothing is shared unless you add a folder here. IronMX does not search your computer. Everyone on the networks can see and "
                                          "download what is in these folders, so share only files you have the right to share."), pageWidth));
    }
    void load(const Setup &setup) override
    {
        rules = setup.shares;
        consent->SetValue(setup.sharing);
        winmx->SetValue(static_cast<int>(setup.announce.winmx));
        opennap->SetValue(static_cast<int>(setup.announce.opennap));
        show();
    }
    bool accept(Setup &setup, wxString &) override
    {
        setup.shares = rules;
        setup.sharing = consent->GetValue() && !rules.empty();
        setup.announce = {static_cast<std::size_t>(winmx->GetValue()), static_cast<std::size_t>(opennap->GetValue())};
        return true;
    }
private:
    wxListBox *list;
    wxCheckBox *consent;
    wxSpinCtrl *winmx, *opennap;
    std::vector<SharedFolderRule> rules;
    void show()
    {
        const auto at = list->GetSelection();
        list->Clear();
        for (const auto &rule : rules)
            list->Append(wxString::FromUTF8(rule.path.u8string()) + (rule.extensions.empty() ? wxString() : "  (" + display(rule.extensions) + ")"));
        if (at != wxNOT_FOUND && at < static_cast<int>(rules.size()))
            list->SetSelection(at);
        consent->Enable(!rules.empty());
        if (rules.empty())
            consent->SetValue(false);
    }
    void add()
    {
        wxDirDialog dialog(this, _("Choose a folder to share"), wxGetHomeDir(), wxDD_DIR_MUST_EXIST);
        if (dialog.ShowModal() != wxID_OK)
            return;
        std::error_code error;
        const auto path = fs::canonical(fs::u8path(utf8(dialog.GetPath())), error);
        if (error || path == path.root_path()) {
            errorBox(this, _("Choose a folder inside the file system, not all of it."));
            return;
        }
        if (std::error_code none; fs::equivalent(path, fs::u8path(utf8(wxGetHomeDir())), none) &&
            !askBox(this, _("This is your whole home folder. It can hold private files. Share all of it?"), _("Shared Folders")))
            return;
        if (std::any_of(rules.begin(), rules.end(), [&](const auto &rule) { return rule.path == path; }))
            return;
        const bool first = rules.empty();
        rules.push_back({path, {}, true});
        show();
        if (first)
            consent->SetValue(true);
    }
};

class Queuing : public SetupPage {
public:
    Queuing(wxWindow *parent, bool wizard) : SetupPage(parent), brief(wizard)
    {
        SetSizer(new wxBoxSizer(wxVERTICAL));
        auto *in = group(*this, _("Downloads"));
        downloads = number(in->GetStaticBox(), in, _("Max total downloads"), 1, 32);
        if (!brief)
            sources = number(in->GetStaticBox(), in, _("Max users for one file"), 1, 32);
        auto *out = group(*this, _("Uploads"));
        uploads = number(out->GetStaticBox(), out, _("Max total uploads"), 0, 32);
        if (!brief) {
            perUser = number(out->GetStaticBox(), out, _("Max uploads per user"), 1, 32);
            queue = number(out->GetStaticBox(), out, _("Users allowed to wait in the queue"), 0, 500);
        } else {
            auto *rate = group(*this, _("Bandwidth Throttle"));
            down = number(rate->GetStaticBox(), rate, _("Downloads"), 0, 1048576, _("KB per second"));
            up = number(rate->GetStaticBox(), rate, _("Uploads"), 0, 1048576, _("KB per second"));
            rate->Add(label(rate->GetStaticBox(), _("0 means no limit.")), 0, wxALL, 3);
        }
    }
    void load(const Setup &setup) override
    {
        const auto &t = setup.transfers;
        downloads->SetValue(static_cast<int>(t.downloads));
        uploads->SetValue(static_cast<int>(t.uploads));
        if (brief) {
            down->SetValue(static_cast<int>(t.downKiB));
            up->SetValue(static_cast<int>(t.upKiB));
        } else {
            sources->SetValue(static_cast<int>(t.sources));
            perUser->SetValue(static_cast<int>(t.perUser));
            queue->SetValue(static_cast<int>(t.queueLimit));
        }
    }
    bool accept(Setup &setup, wxString &) override
    {
        auto &t = setup.transfers;
        const auto read = [](wxSpinCtrl *control) { return static_cast<unsigned>(control->GetValue()); };
        t.downloads = read(downloads);
        t.uploads = read(uploads);
        if (brief) {
            t.downKiB = read(down);
            t.upKiB = read(up);
        } else {
            t.sources = read(sources);
            t.perUser = read(perUser);
            t.queueLimit = read(queue);
        }
        return true;
    }
private:
    bool brief;
    wxSpinCtrl *downloads, *uploads, *sources = nullptr, *perUser = nullptr, *queue = nullptr, *down = nullptr, *up = nullptr;
};

class Throttle : public SetupPage {
public:
    explicit Throttle(wxWindow *parent) : SetupPage(parent)
    {
        SetSizer(new wxBoxSizer(wxVERTICAL));
        auto *box = group(*this, _("Bandwidth Throttle"));
        down = number(box->GetStaticBox(), box, _("Limit downloads to"), 0, 1048576, _("KB per second"));
        up = number(box->GetStaticBox(), box, _("Limit uploads to"), 0, 1048576, _("KB per second"));
        GetSizer()->Add(new Words(this, _("0 means no limit. The limits cover file transfers on all networks together. Chat and searches are small and are "
                                          "not limited."), pageWidth));
    }
    void load(const Setup &setup) override
    {
        down->SetValue(static_cast<int>(setup.transfers.downKiB));
        up->SetValue(static_cast<int>(setup.transfers.upKiB));
    }
    bool accept(Setup &setup, wxString &) override
    {
        setup.transfers.downKiB = static_cast<unsigned>(down->GetValue());
        setup.transfers.upKiB = static_cast<unsigned>(up->GetValue());
        return true;
    }
private:
    wxSpinCtrl *down, *up;
};

// A small picture of the scheme with sample rows.
class Sample : public wxWindow {
public:
    explicit Sample(wxWindow *parent) : wxWindow(parent, wxID_ANY, wxDefaultPosition, parent->FromDIP(wxSize(pageWidth, 118)), wxBORDER_SUNKEN)
    {
        SetName(_("Preview"));
        SetBackgroundStyle(wxBG_STYLE_PAINT);
        Bind(wxEVT_PAINT, [this](wxPaintEvent &) {
            wxAutoBufferedPaintDC dc(this);
            const auto size = GetClientSize();
            const auto colour = [this](int role) { return scheme.inks[static_cast<std::size_t>(role)]; };
            dc.SetBackground(wxBrush(colour(Surface)));
            dc.Clear();
            wxFont font = classicFont();
            font.SetPointSize(scheme.points);
            dc.SetFont(font);
            const int line = dc.GetCharHeight() + 2;
            dc.SetPen(*wxTRANSPARENT_PEN);
            dc.SetBrush(wxBrush(colour(Chrome)));
            dc.DrawRectangle(0, 0, size.x, line + 4);
            dc.SetTextForeground(colour(ChromeInk));
            dc.DrawText(_("File"), 6, 2);
            dc.DrawText(_("Status"), size.x / 2, 2);
            int y = line + 6;
            const auto row = [&](const wxString &a, int first, const wxString &b, int second) {
                dc.SetTextForeground(colour(first));
                dc.DrawText(a, 6, y);
                dc.SetTextForeground(colour(second));
                dc.DrawText(b, size.x / 2, y);
                y += line;
            };
            row("example.mp3", Active, "42%", Active);
            row("example.ogg", RemotelyQueued, _("Remotely Queued 3"), RemotelyQueued);
            dc.SetBrush(wxBrush(colour(Selected)));
            dc.DrawRectangle(0, y, size.x, line);
            row("example.avi", SelectedText, _("Completed"), SelectedText);
            int x = 6;
            for (const auto &[text, role] : {std::pair<wxString, int>{"Someone_12345: ", ChatNameInk}, {_("hello there"), ChatInk}, {"   * waves", ChatActionInk}}) {
                dc.SetTextForeground(colour(role));
                dc.DrawText(text, x, y);
                x += dc.GetTextExtent(text).x;
            }
        });
    }
    void show(const Theme &next) { scheme = next; Refresh(); }
private:
    Theme scheme = theme();
};

class Colours : public wxDialog {
public:
    Colours(wxWindow *parent, Theme scheme) : wxDialog(parent, wxID_ANY, _("Colors"), wxDefaultPosition, wxDefaultSize, wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER),
                                              result(std::move(scheme))
    {
        auto *layout = new wxBoxSizer(wxVERTICAL);
        auto *scroll = new wxScrolledWindow(this, wxID_ANY, wxDefaultPosition, FromDIP(wxSize(380, 330)), wxVSCROLL | wxBORDER_SUNKEN);
        auto *grid = new wxFlexGridSizer(2, 3, 12);
        grid->AddGrowableCol(0);
        for (int role = 0; role < InkCount; ++role) {
            grid->Add(label(scroll, inkLabel(role)), 0, wxALIGN_CENTER_VERTICAL | wxLEFT, 6);
            auto *pick = new wxColourPickerCtrl(scroll, wxID_ANY, result.inks[static_cast<std::size_t>(role)]);
            pick->SetName(inkLabel(role));
            pick->Bind(wxEVT_COLOURPICKER_CHANGED, [this, role](wxColourPickerEvent &event) {
                result.inks[static_cast<std::size_t>(role)] = event.GetColour();
                sample->show(result);
            });
            grid->Add(pick, 0, wxRIGHT, 6);
        }
        scroll->SetSizer(grid);
        scroll->SetScrollRate(0, FromDIP(12));
        layout->Add(scroll, 1, wxEXPAND | wxALL, 8);
        sample = new Sample(this);
        sample->show(result);
        layout->Add(sample, 0, wxEXPAND | wxLEFT | wxRIGHT, 8);
        layout->Add(CreateButtonSizer(wxOK | wxCANCEL), 0, wxEXPAND | wxALL, 8);
        SetSizerAndFit(layout);
        CentreOnParent();
    }
    Theme result;
private:
    Sample *sample;
};

class Look : public SetupPage {
public:
    Look(wxWindow *parent, std::function<void(const Theme &)> show) : SetupPage(parent), preview(std::move(show))
    {
        SetSizer(new wxBoxSizer(wxVERTICAL));
        const auto button = [&](const wxString &text, std::function<void()> run) {
            GetSizer()->Add(new ClassicButton(this, text, std::move(run)), 0, wxEXPAND | wxBOTTOM, 4);
        };
        button(_("Load Standard Dark Background / Light Text Defaults"), [this] { preset(Appearance::Dark); });
        button(_("Load Standard Light Background / Dark Text Defaults"), [this] { preset(Appearance::Classic); });
        button(_("Change Colors..."), [this] {
            Colours dialog(this, scheme);
            if (dialog.ShowModal() == wxID_OK) custom(dialog.result);
        });
        button(_("Load Color Scheme From File..."), [this] {
            wxFileDialog file(this, _("Load Color Scheme"), "", "", _("IronMX color schemes (*.ironmx-colours)|*.ironmx-colours|All files|*"), wxFD_OPEN | wxFD_FILE_MUST_EXIST);
            if (file.ShowModal() != wxID_OK)
                return;
            std::ifstream input(fs::u8path(utf8(file.GetPath())), std::ios::binary);
            std::string data(4097, '\0');
            input.read(data.data(), static_cast<std::streamsize>(data.size()));
            data.resize(static_cast<std::size_t>(input.gcount()));
            Theme next;
            if (readTheme(data, next)) custom(next);
            else errorBox(this, _("This file is not an IronMX color scheme."));
        });
        button(_("Save Current Color Scheme To File..."), [this] {
            wxFileDialog file(this, _("Save Color Scheme"), "", "my.ironmx-colours", _("IronMX color schemes (*.ironmx-colours)|*.ironmx-colours"), wxFD_SAVE | wxFD_OVERWRITE_PROMPT);
            if (file.ShowModal() != wxID_OK)
                return;
            std::ofstream output(fs::u8path(utf8(file.GetPath())), std::ios::binary);
            if (!(output << writeTheme(scheme)).flush())
                errorBox(this, _("The color scheme could not be written."));
        });
        auto *row = new wxBoxSizer(wxHORIZONTAL);
        row->Add(label(this, _("Text size")), 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 6);
        points = new wxSpinCtrl(this, wxID_ANY, "", wxDefaultPosition, FromDIP(wxSize(70, -1)), wxSP_ARROW_KEYS, 7, 20, 8);
        points->SetName(_("Text size"));
        points->Bind(wxEVT_SPINCTRL, [this](wxSpinEvent &) {
            auto next = scheme;
            next.points = points->GetValue();
            custom(next);
        });
        row->Add(points);
        GetSizer()->Add(row, 0, wxTOP | wxBOTTOM, 6);
        sample = new Sample(this);
        GetSizer()->Add(sample, 0, wxEXPAND);
    }
    void load(const Setup &setup) override
    {
        appearance = setup.appearance;
        scheme = setup.colours;
        points->SetValue(scheme.points);
        sample->show(scheme);
    }
    bool accept(Setup &setup, wxString &) override
    {
        setup.appearance = appearance;
        setup.colours = scheme;
        return true;
    }
private:
    std::function<void(const Theme &)> preview;
    Appearance appearance = Appearance::Dark;
    Theme scheme;
    wxSpinCtrl *points;
    Sample *sample;
    void preset(Appearance next)
    {
        appearance = next;
        apply(classicTheme(next));
    }
    void custom(const Theme &next)
    {
        appearance = Appearance::Custom;
        apply(next);
    }
    void apply(const Theme &next)
    {
        scheme = next;
        points->SetValue(scheme.points);
        sample->show(scheme);
        preview(scheme);
    }
};

// ---- Pages that only the Settings window has

class PeerNetwork : public SetupPage {
public:
    PeerNetwork(wxWindow *parent, Client &owner) : SetupPage(parent), client(owner)
    {
        SetSizer(new wxBoxSizer(wxVERTICAL));
        auto *box = group(*this, _("WinMX Peer Network"));
        auto *panel = box->GetStaticBox();
        start = new wxCheckBox(panel, wxID_ANY, _("Connect when IronMX starts"));
        box->Add(start, 0, wxALL, 5);
        box->Add(new Words(panel, _("IronMX finds a primary user through the community's cache servers and tries again by itself when a connection is lost. "
                                    "The kind of connection is under Internet Connection."), pageWidth - 20), 0, wxALL, 5);
        auto *list = group(*this, _("Blocked Addresses"));
        panel = list->GetStaticBox();
        state = new Words(panel, " ", pageWidth - 20);
        list->Add(state, 0, wxEXPAND | wxALL, 5);
        auto *row = new wxBoxSizer(wxHORIZONTAL);
        row->Add(new ClassicButton(panel, _("Load My Own List..."), [this] {
            wxFileDialog file(this, _("Load a list of blocked addresses"), "", "", _("Text files (*.txt)|*.txt|All files|*"), wxFD_OPEN | wxFD_FILE_MUST_EXIST);
            if (file.ShowModal() != wxID_OK)
                return;
            try {
                std::ifstream input(fs::u8path(utf8(file.GetPath())), std::ios::binary);
                const auto rules = WpnBlocklist::read(input);
                if (!rules.size())
                    throw std::runtime_error("No addresses were found in this file.");
                client.settings.setWpnBlocklist(rules);
                show();
            } catch (const std::exception &error) { errorBox(this, display(error.what())); }
        }), 1, wxRIGHT, 4);
        row->Add(new ClassicButton(panel, _("Clear My Own List"), [this] {
            if (client.settings.wpnBlocklist().size() && askBox(this, _("Clear the addresses you loaded? The community list stays in use."), _("Blocked Addresses"))) {
                client.settings.setWpnBlocklist({});
                show();
            }
        }), 1);
        list->Add(row, 0, wxEXPAND | wxALL, 4);
        list->Add(new Words(panel, _("The community list blocks known attackers of the network. IronMX downloads it each time you connect and does not connect without it."),
                            pageWidth - 20), 0, wxALL, 5);
    }
    void load(const Setup &setup) override { start->SetValue(setup.connectOnStart); show(); }
    bool accept(Setup &setup, wxString &) override { setup.connectOnStart = start->GetValue(); return true; }
private:
    Client &client;
    wxCheckBox *start;
    wxStaticText *state;
    void show()
    {
        const auto date = client.settings.communitySnapshotDate();
        state->SetLabel(wxString::Format(_("Your own list: %zu address ranges.\nCommunity list: %s."), client.settings.wpnBlocklist().size(),
                                         date.empty() ? _("not downloaded yet") : wxString::Format(_("last saved %s UTC"), display(date))));
    }
};

class NapNetworks : public SetupPage {
public:
    explicit NapNetworks(wxWindow *parent) : SetupPage(parent)
    {
        SetSizer(new wxBoxSizer(wxVERTICAL));
        auto *box = group(*this, _("OpenNap Networks"));
        box->Add(new Words(box->GetStaticBox(), _("OpenNap and SlavaNap servers are kept on the Networks page, under OpenNap Protocol Networks. Each server has its own user name, "
                                                  "and can connect by itself when IronMX starts.\n\nPasswords are kept in your system keyring, never in the IronMX settings. "
                                                  "OpenNap sends them without encryption, so use a password you use nowhere else."), pageWidth - 20), 0, wxALL, 6);
    }
};

class ChatOptions : public SetupPage {
public:
    ChatOptions(wxWindow *parent, Client &owner) : SetupPage(parent), client(owner)
    {
        SetSizer(new wxBoxSizer(wxVERTICAL));
        auto *box = group(*this, _("Channels"));
        history = new wxCheckBox(box->GetStaticBox(), wxID_ANY, _("Keep conversations on this computer"));
        box->Add(history, 0, wxALL, 5);
        box->Add(new Words(box->GetStaticBox(), _("When this is on, the last lines are shown again when you return to a channel or a private message. They are stored without encryption in "
                                                  "your IronMX profile. IronMX keeps the newest 2,000 lines."), pageWidth - 20), 0, wxALL, 5);
        GetSizer()->Add(new Words(this, _("Time stamps and the backscroll limit are in each channel, under Commands. Chat colors are under Appearance."), pageWidth));
    }
    void load(const Setup &setup) override { history->SetValue(setup.chatHistory); }
    bool accept(Setup &setup, wxString &) override { setup.chatHistory = history->GetValue(); return true; }
private:
    Client &client;
    wxCheckBox *history;
};

class SearchOptions : public SetupPage {
public:
    explicit SearchOptions(wxWindow *parent) : SetupPage(parent)
    {
        SetSizer(new wxBoxSizer(wxVERTICAL));
        auto *box = group(*this, _("Default Download Parameters"));
        auto *panel = box->GetStaticBox();
        find = new ClassicButton(panel, "", [this] {
            ActionMenu menu;
            minuteChoices(menu, minutes, [this](unsigned next) { minutes = next; show(); });
            find->popup(menu);
        });
        wait = new ClassicButton(panel, "", [this] {
            ActionMenu menu;
            queueChoices(menu, queue, [this](unsigned next) { queue = next; show(); });
            wait->popup(menu);
        });
        box->Add(find, 0, wxEXPAND | wxALL, 4);
        box->Add(wait, 0, wxEXPAND | wxALL, 4);
        GetSizer()->Add(new Words(this, _("Auto Find Sources looks for more users with the same file while a download is not finished.\n\n"
                                          "Auto Enter Queue waits in another user's queue when it is no longer than this number.\n\n"
                                          "Both can be changed for a single download in Transfers."), pageWidth));
    }
    void load(const Setup &setup) override
    {
        minutes = setup.transfers.findMinutes;
        queue = setup.transfers.enterQueue;
        show();
    }
    bool accept(Setup &setup, wxString &) override
    {
        setup.transfers.findMinutes = minutes;
        setup.transfers.enterQueue = queue;
        return true;
    }
private:
    ClassicButton *find, *wait;
    unsigned minutes = 0, queue = 0;
    void show()
    {
        find->SetLabel(findLabel(minutes));
        wait->SetLabel(queueLabel(queue));
    }
};

class Miscellaneous : public SetupPage {
public:
    Miscellaneous(wxWindow *parent, Client &client) : SetupPage(parent)
    {
        SetSizer(new wxBoxSizer(wxVERTICAL));
        auto *box = group(*this, _("When the main window is closed"));
        confirm = new wxCheckBox(box->GetStaticBox(), wxID_ANY, _("Ask first when transfers are running"));
        box->Add(confirm, 0, wxALL, 6);
        auto *where = group(*this, _("Your IronMX profile"));
        auto *path = new wxTextCtrl(where->GetStaticBox(), wxID_ANY, wxString::FromUTF8(client.directory.u8string()), wxDefaultPosition, wxDefaultSize, wxTE_READONLY);
        path->SetName(_("Profile folder"));
        where->Add(path, 0, wxEXPAND | wxALL, 6);
        where->Add(new Words(where->GetStaticBox(), _("Settings, the server list and unfinished downloads are recorded here. IronMX sends no usage data to anyone."), pageWidth - 20), 0, wxALL, 6);
    }
    void load(const Setup &setup) override { confirm->SetValue(setup.confirmExit); }
    bool accept(Setup &setup, wxString &) override { setup.confirmExit = confirm->GetValue(); return true; }
private:
    wxCheckBox *confirm;
};

class Welcome : public SetupPage {
public:
    explicit Welcome(wxWindow *parent) : SetupPage(parent)
    {
        SetSizer(new wxBoxSizer(wxVERTICAL));
        GetSizer()->Add(new Words(this, _("Welcome to IronMX"), pageWidth, true), 0, wxBOTTOM, 10);
        GetSizer()->Add(new Words(this, _("IronMX searches, chats and trades files on the WinMX Peer Network and on OpenNap and SlavaNap servers.\n\n"
                                          "The next few pages ask for a user name, how your computer reaches the Internet, and where files go. "
                                          "Nothing is shared and nothing is contacted until you say so.\n\n"
                                          "These networks are old and have no encryption. The people you chat and trade with can see your network address.\n\n"
                                          "IronMX is an independent program. It is not made by, or connected to, the makers of WinMX.\n\n"
                                          "Click Next to continue."), pageWidth));
    }
};

class Finish : public SetupPage {
public:
    explicit Finish(wxWindow *parent) : SetupPage(parent)
    {
        SetSizer(new wxBoxSizer(wxVERTICAL));
        GetSizer()->Add(new Words(this, _("IronMX is ready"), pageWidth, true), 0, wxBOTTOM, 8);
        auto *box = group(*this, _("Your choices"));
        summary = new wxFlexGridSizer(2, 3, 10);
        summary->AddGrowableCol(1);
        panel = box->GetStaticBox();
        box->Add(summary, 0, wxEXPAND | wxALL, 6);
        now = new wxCheckBox(this, wxID_ANY, _("Connect to the WinMX Peer Network now"));
        always = new wxCheckBox(this, wxID_ANY, _("Connect every time IronMX starts"));
        GetSizer()->Add(now, 0, wxTOP, 4);
        GetSizer()->Add(always, 0, wxTOP, 4);
        GetSizer()->Add(new Words(this, _("Nothing has been saved yet. Click Finish to save, or << Back to change something."), pageWidth), 0, wxTOP, 12);
    }
    void load(const Setup &setup) override
    {
        summary->Clear(true);
        const auto row = [&](const wxString &name, const wxString &value) {
            summary->Add(label(panel, name));
            auto *text = label(panel, "");
            text->SetLabelText(wxControl::Ellipsize(value, wxClientDC(this), wxELLIPSIZE_MIDDLE, FromDIP(220)));
            text->SetToolTip(value);
            summary->Add(text, 1, wxEXPAND);
        };
        row(_("User name:"), display(setup.profile.nickname));
        row(_("Connection:"), wxString::FromUTF8(lineChoices[setup.profile.lineType]) + (setup.primary.wanted && Client::primaryProblem(setup.profile).empty() ? _(", primary") : _(", secondary")));
        row(_("Incoming TCP:"), setup.profile.dataPort ? wxString::Format(setup.profile.forward ? _("port %u, through your router") : _("port %u"),
                                                                       static_cast<unsigned>(setup.profile.dataPort)) : _("firewalled"));
        row(_("Incoming files:"), wxString::FromUTF8(setup.incoming));
        row(_("Shared folders:"), setup.shares.empty() ? _("none") : wxString::Format(setup.sharing ? _("%zu") : _("%zu, sharing is off"), setup.shares.size()));
        row(_("Transfers:"), wxString::Format(_("%u downloads, %u uploads at once"), setup.transfers.downloads, setup.transfers.uploads));
        always->SetValue(setup.connectOnStart);
        Layout();
    }
    bool accept(Setup &setup, wxString &) override
    {
        setup.connectOnStart = always->GetValue();
        return true;
    }
    bool connectNow() const { return now->GetValue(); }
private:
    wxWindow *panel;
    wxFlexGridSizer *summary;
    wxCheckBox *now, *always;
};

class SettingsWindow : public wxDialog {
public:
    SettingsWindow(wxWindow *parent, Client &owner, std::function<void()> done, std::function<void(const Theme &)> show)
        : wxDialog(parent, wxID_ANY, _("Settings"), wxDefaultPosition, wxDefaultSize, wxDEFAULT_DIALOG_STYLE), client(owner), applied(std::move(done)),
          draft(Setup::load(owner))
    {
        auto *layout = new wxBoxSizer(wxHORIZONTAL);
        SetSizer(layout);
        auto *left = new wxBoxSizer(wxVERTICAL);
        left->Add(new ClassicButton(this, _("Setup Wizard..."), [this] {
            if (store()) {
                wizard = true;
                EndModal(wxID_OK);
            }
        }), 0, wxEXPAND | wxBOTTOM, 6);
        tree = new wxTreeCtrl(this, wxID_ANY, wxDefaultPosition, FromDIP(wxSize(190, 300)), wxTR_HAS_BUTTONS | wxTR_LINES_AT_ROOT | wxTR_HIDE_ROOT | wxTR_SINGLE | wxBORDER_SUNKEN);
        tree->SetName(_("Settings pages"));
        left->Add(tree, 1, wxEXPAND | wxBOTTOM, 6);
        left->Add(new ClassicButton(this, _("Close"), [this] { if (store()) EndModal(wxID_OK); }), 0, wxEXPAND);
        layout->Add(left, 0, wxEXPAND | wxALL, 8);
        stage = new wxPanel(this);
        stage->SetSizer(new wxBoxSizer(wxVERTICAL));
        stage->SetMinSize(FromDIP(wxSize(pageWidth + 16, 360)));
        layout->Add(stage, 1, wxEXPAND | wxTOP | wxRIGHT | wxBOTTOM, 8);
        const auto root = tree->AddRoot("");
        const auto add = [&](const wxTreeItemId &under, const wxString &title, const char *id, SetupPage *page) {
            const auto item = tree->AppendItem(under, title);
            page->Hide();
            page->load(draft);
            stage->GetSizer()->Add(page, 1, wxEXPAND);
            pages.push_back({item, id, page});
            return item;
        };
        add(root, _("Appearance"), "appearance", new Look(stage, std::move(show)));
        const auto internet = add(root, _("Internet Connection"), "internet", new Internet(stage));
        add(internet, _("Incoming TCP Connections"), "tcp", new IncomingTcp(stage, client));
        add(internet, _("In/Out UDP Packets"), "udp", new IncomingUdp(stage));
        add(internet, _("Primary or Secondary"), "mode", new Mode(stage));
        add(internet, _("Primary Limits"), "limits", new Capacity(stage));
        tree->Expand(internet);
        const auto network = add(root, _("WinMX Peer Network"), "winmx", new PeerNetwork(stage, client));
        add(network, _("Network Identity"), "identity", new Identity(stage));
        tree->Expand(network);
        add(root, _("OpenNap Networks"), "opennap", new NapNetworks(stage));
        add(root, _("Shared Files"), "shares", new Shares(stage));
        add(root, _("Channels"), "chat", new ChatOptions(stage, client));
        add(root, _("Search"), "search", new SearchOptions(stage));
        const auto transfers = add(root, _("File Transfers"), "transfers", new Folder(stage, false));
        add(transfers, _("Queuing"), "queuing", new Queuing(stage, false));
        tree->Expand(transfers);
        add(root, _("Bandwidth Throttle"), "bandwidth", new Throttle(stage));
        add(root, _("Miscellaneous"), "misc", new Miscellaneous(stage, client));
        tree->Bind(wxEVT_TREE_SEL_CHANGING, [this](wxTreeEvent &event) { if (current && !store()) event.Veto(); });
        tree->Bind(wxEVT_TREE_SEL_CHANGED, [this](wxTreeEvent &event) { reveal(event.GetItem()); });
        Bind(wxEVT_CLOSE_WINDOW, [this](wxCloseEvent &) { if (store()) EndModal(wxID_OK); });
        Bind(wxEVT_CHAR_HOOK, [this](wxKeyEvent &event) {
            if (event.GetKeyCode() == WXK_ESCAPE) { if (store()) EndModal(wxID_OK); }
            else event.Skip();
        });
        Fit();
        CentreOnParent();
    }

    void open(const std::string &id)
    {
        for (const auto &page : pages)
            if (page.id == id || (id.empty() && page.id == "appearance")) {
                tree->SelectItem(page.item);
                reveal(page.item);
                return;
            }
    }
    bool wizard = false;

private:
    struct Entry { wxTreeItemId item; std::string id; SetupPage *page; };
    Client &client;
    std::function<void()> applied;
    Setup draft;
    wxTreeCtrl *tree;
    wxPanel *stage;
    std::vector<Entry> pages;
    SetupPage *current = nullptr;

    void reveal(const wxTreeItemId &item)
    {
        for (const auto &entry : pages) {
            entry.page->Show(entry.item == item);
            if (entry.item == item) {
                current = entry.page;
                current->load(draft);
            }
        }
        stage->Layout();
    }

    bool store()
    {
        if (!current)
            return true;
        wxString problem;
        Setup next = draft;
        if (!current->accept(next, problem)) {
            if (!problem.Trim().empty())
                errorBox(this, problem, _("Settings"));
            return false;
        }
        try {
            next.save(client);
            draft = next;
            applied();
            return true;
        } catch (const std::exception &error) {
            errorBox(this, _("The settings could not be saved.\n") + display(error.what()), _("Settings"));
            return false;
        }
    }
};

class Wizard : public wxDialog {
public:
    Wizard(wxWindow *parent, Client &owner, bool first, std::function<void(const Theme &)> show)
        : wxDialog(parent, wxID_ANY, _("IronMX Setup Wizard"), wxDefaultPosition, wxDefaultSize, wxDEFAULT_DIALOG_STYLE), client(owner), draft(Setup::load(owner))
    {
        if (first && !draft.profile.dataPort)
            draft.profile.dataPort = 6699;
        auto *layout = new wxBoxSizer(wxVERTICAL);
        SetSizer(layout);
        title = new wxStaticText(this, wxID_ANY, "");
        title->SetFont(classicFont(true));
        layout->Add(title, 0, wxEXPAND | wxALL, 10);
        layout->Add(new wxStaticLine(this), 0, wxEXPAND);
        stage = new wxPanel(this);
        stage->SetSizer(new wxBoxSizer(wxVERTICAL));
        stage->SetMinSize(FromDIP(wxSize(pageWidth + 60, 330)));
        layout->Add(stage, 1, wxEXPAND | wxALL, 14);
        layout->Add(new wxStaticLine(this), 0, wxEXPAND);
        auto *foot = new wxBoxSizer(wxHORIZONTAL);
        progress = label(this, "");
        foot->Add(progress, 1, wxALIGN_CENTER_VERTICAL);
        const auto button = [&](const wxString &text, std::function<void()> run) {
            auto *item = new ClassicButton(this, text, std::move(run));
            item->setWidth(12);
            foot->Add(item, 0, wxLEFT, 4);
            return item;
        };
        back = button(_("<< Back"), [this] { wxString ignored; go(at - 1); });
        next = button(_("Next >>"), [this] { forward(); });
        button(_("Cancel"), [this] { cancel(); });
        layout->Add(foot, 0, wxEXPAND | wxALL, 10);
        const auto add = [&](const wxString &name, SetupPage *page) {
            page->Hide();
            stage->GetSizer()->Add(page, 1, wxEXPAND);
            pages.emplace_back(name, page);
        };
        add(_("Welcome"), new Welcome(stage));
        add(_("Network Identity"), new Identity(stage));
        add(_("Internet Connection"), new Internet(stage));
        add(_("Incoming TCP Connections"), new IncomingTcp(stage, client));
        add(_("In/Out UDP Packets"), new IncomingUdp(stage));
        add(_("Connection Mode"), new Mode(stage));
        add(_("Incoming Files"), new Folder(stage, true));
        add(_("Shared Files"), new Shares(stage));
        add(_("Transfer Preferences"), new Queuing(stage, true));
        add(_("Appearance"), new Look(stage, std::move(show)));
        add(_("Finish"), finish = new Finish(stage));
        Bind(wxEVT_CLOSE_WINDOW, [this](wxCloseEvent &) { cancel(); });
        Bind(wxEVT_CHAR_HOOK, [this](wxKeyEvent &event) {
            if (event.GetKeyCode() == WXK_ESCAPE)
                cancel();
            else if (event.GetKeyCode() == WXK_RETURN && !dynamic_cast<ClassicButton *>(FindFocus()))
                forward();
            else
                event.Skip();
        });
        Fit();
        CentreOnParent();
        go(0);
    }
    bool connectNow() const { return finish->connectNow(); }

private:
    Client &client;
    Setup draft;
    wxStaticText *title, *progress;
    wxPanel *stage;
    ClassicButton *back, *next;
    Finish *finish;
    std::vector<std::pair<wxString, SetupPage *>> pages;
    std::size_t at = 0;

    void go(std::size_t index)
    {
        if (index >= pages.size())
            return;
        at = index;
        for (std::size_t i = 0; i < pages.size(); ++i)
            pages[i].second->Show(i == at);
        pages[at].second->load(draft);
        title->SetLabel(pages[at].first);
        progress->SetLabel(wxString::Format(_("Page %zu of %zu"), at + 1, pages.size()));
        back->Enable(at > 0);
        next->SetLabel(at + 1 == pages.size() ? _("Finish") : _("Next >>"));
        stage->Layout();
        // The first field, or Next on a page that has none.
        std::function<wxWindow *(wxWindow *)> field = [&](wxWindow *parent) -> wxWindow * {
            for (auto *child : parent->GetChildren()) {
                if (!child->IsThisEnabled() || !child->IsShown())
                    continue;
                if (dynamic_cast<wxTextCtrl *>(child) || dynamic_cast<wxSpinCtrl *>(child))
                    return child;
                if (auto *radio = dynamic_cast<wxRadioButton *>(child); radio && radio->GetValue())
                    return child;
                if (auto *inside = field(child))
                    return inside;
            }
            return nullptr;
        };
        auto *first = field(pages[at].second);
        (first ? first : next)->SetFocus();
    }

    void forward()
    {
        wxString problem;
        if (!pages[at].second->accept(draft, problem)) {
            if (!problem.Trim().empty())
                errorBox(this, problem, _("Setup Wizard"));
            return;
        }
        if (at + 1 < pages.size()) {
            go(at + 1);
            return;
        }
        try {
            draft.save(client);
            client.settings.setDesktopLayout("wizard-state", "complete"); // Only after everything is stored.
            EndModal(wxID_OK);
        } catch (const std::exception &error) {
            errorBox(this, _("The settings could not be saved. Nothing was changed.\n") + display(error.what()), _("Setup Wizard"));
        }
    }

    void cancel()
    {
        if (at && !askBox(this, _("Leave the wizard? Your answers are not saved."), _("Setup Wizard")))
            return;
        EndModal(wxID_CANCEL);
    }
};

} // namespace

void showSettings(wxWindow *parent, Client &client, Shell &, const char *page, std::function<void()> applied, std::function<void(const Theme &)> preview)
{
    bool wizard = false;
    {
        SettingsWindow window(parent, client, applied, preview);
        window.open(page ? page : "");
        window.ShowModal();
        wizard = window.wizard;
    }
    if (wizard) {
        bool connect = false;
        if (showWizard(parent, client, false, preview, connect) && connect)
            client.connectWinMx();
        applied();
    }
}

bool showWizard(wxWindow *parent, Client &client, bool firstRun, std::function<void(const Theme &)> preview, bool &connectNow)
{
    Wizard wizard(parent, client, firstRun, preview);
    const bool saved = wizard.ShowModal() == wxID_OK;
    connectNow = saved && wizard.connectNow();
    if (!saved)
        preview(savedTheme(client.settings));
    return saved;
}

bool wizardPending(const Client &client) { return client.settings.desktopLayout("wizard-state") == "pending"; }

void showHelp(wxWindow *parent, const char *topic)
{
    wxDialog dialog(parent, wxID_ANY, _("IronMX Help"), wxDefaultPosition, parent->FromDIP(wxSize(600, 430)), wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER);
    auto *layout = new wxBoxSizer(wxVERTICAL);
    dialog.SetSizer(layout);
    auto *body = new wxBoxSizer(wxHORIZONTAL);
    struct Topic { const char *id; wxString title, text; };
    const std::vector<Topic> topics{
        {"start", _("Getting started"), _("1. On Networks, click Connect. The light turns green when you are on the network.\n"
            "2. On Search, type a few words and press Enter. Double-click a result to download it.\n"
            "3. Watch it on Transfers. Finished files are in your incoming files folder.\n\n"
            "Run Settings > Setup Wizard at any time to go through the first questions again.")},
        {"search", _("Searching"), _("All words must be in the file name. Put - before a word to leave files out, and ~ before a word that must be part of the name.\n\n"
            "Files with the same content are shown as one row. Click + to see each user. Green speeds are fast connections and red ones are slow or unknown. "
            "Green status text means the user has a free upload slot.\n\n"
            "Right-click a result to browse the user's files, send a message or look up the user. A browse opens in its own tab.")},
        {"transfers", _("Transfers"), _("You never need an address or a port. IronMX asks the other user, and tries the other direction when one of you is behind a firewall. "
            "If you both are, the transfer cannot work. Settings, Internet Connection, Incoming TCP Connections can open a port on your router.\n\n"
            "AFS is Auto Find Sources, AEQ is Auto Enter Queue. Cancel stops a download and keeps the part you have. Clear removes the row. Load Incomplete brings back "
            "unfinished downloads. Delete File removes the partial data.")},
        {"help-chat", _("Chat"), _("Double-click a channel to join it. To join a channel that is not in the list, paste its whole name, such as Name_0123456789AB, and press Enter.\n\n"
            "Type /me or /action before a line to act. Other lines that start with / go to the channel, and its host decides who may use them. The Commands button lists the "
            "published ones.\n\nColors: #c1# to #c9# and #c48# to #c75# in a message, topic or name change the color from there on. #c1# is normal text.\n\n"
            "Press Tab to complete a user name. Press the Up arrow to repeat an earlier line.\n\n"
            "Host opens a channel of your own. The network lists it only during a primary connection. Otherwise programs on this computer can join it.")},
        {"stop", _("Stop Everything"), _("Stop Everything on the Networks page, or Ctrl+Shift+X, ends all connections, channels and transfers at once. It closes the incoming port and "
            "asks your router to remove the port forwarding that IronMX made. Entries of other programs stay.\n\nPartial downloads are kept. Nothing connects again until you click "
            "Connect. If IronMX connects when it starts, it does so again the next time.")},
        {"sharing", _("Sharing"), _("Only folders you add on Shared Files are shared, and only while sharing is on. Hidden files and links are left out. A file that changes while it "
            "is offered is not sent until the list is refreshed.")},
        {"keys", _("Keys"), _("Ctrl+1 to Ctrl+7: the main pages\nCtrl+T: new search\nCtrl+W: close this search or channel\nCtrl+Tab: next tab\nCtrl+A: select all\nCtrl+C: copy the "
            "selected rows\nEnter: the same as a double-click\nShift+F10 or Menu: the right-click menu\nCtrl+Shift+X: stop everything")},
        {"about", _("About IronMX"), _("IronMX is an independent program that works with the WinMX Peer Network, OpenNap and SlavaNap. It contains no WinMX code or artwork, and "
            "is not made or approved by the makers of WinMX.\n\nLicense: GPL-3.0-or-later.\nIron Gate Labs")},
    };
    auto *list = new wxListBox(&dialog, wxID_ANY, wxDefaultPosition, dialog.FromDIP(wxSize(150, -1)));
    list->SetName(_("Topics"));
    auto *text = new wxTextCtrl(&dialog, wxID_ANY, "", wxDefaultPosition, wxDefaultSize, wxTE_MULTILINE | wxTE_READONLY | wxBORDER_SUNKEN);
    text->SetName(_("Help text"));
    int start = 0;
    for (std::size_t i = 0; i < topics.size(); ++i) {
        list->Append(topics[i].title);
        if (std::string_view(topic) == topics[i].id)
            start = static_cast<int>(i);
    }
    const auto show = [&] { text->ChangeValue(topics[static_cast<std::size_t>(list->GetSelection())].text); text->SetInsertionPoint(0); };
    list->Bind(wxEVT_LISTBOX, [&](wxCommandEvent &) { show(); });
    list->SetSelection(start);
    show();
    body->Add(list, 0, wxEXPAND | wxRIGHT, 6);
    body->Add(text, 1, wxEXPAND);
    layout->Add(body, 1, wxEXPAND | wxALL, 8);
    auto *close = new ClassicButton(&dialog, _("Close"), [&] { dialog.EndModal(wxID_OK); });
    close->setWidth(12);
    layout->Add(close, 0, wxALIGN_RIGHT | wxRIGHT | wxBOTTOM, 8);
    dialog.SetEscapeId(wxID_CANCEL);
    const auto leave = [&](wxKeyEvent &event) {
        if (event.GetKeyCode() == WXK_ESCAPE) dialog.EndModal(wxID_CANCEL); else event.Skip();
    };
    dialog.Bind(wxEVT_CHAR_HOOK, leave);
    dialog.CentreOnParent();
    dialog.ShowModal();
}
