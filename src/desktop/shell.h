#pragma once

#include "client.h"
#include "controls.h"

#include <wx/menu.h>
#include <wx/sizer.h>
#include <wx/stattext.h>

// What any page can ask the main window to do.
class Shell {
public:
    virtual ~Shell() = default;
    virtual wxWindow *window() = 0;
    virtual void openPage(int page) = 0;
    virtual void searchFor(const wxString &words, bool start) = 0;
    virtual void browseUser(const Peer &peer) = 0;
    virtual void messageUser(const Peer &peer) = 0;
    virtual void openSettings(const char *page) = 0;
    virtual bool readyToConnect() = 0;   // Shows the one-time notice about these networks.
    virtual bool chooseIncomingFolder() = 0;
    virtual void status(const wxString &text) = 0;
    virtual void stopEverything() = 0;   // At once, without a question.
    virtual void openFile(const std::filesystem::path &file, bool folder) = 0;
};

enum Page { NetworksPage, SharedPage, ChatPage, SearchPage, HotlistPage, TransfersPage, BandwidthPage };

// Menu items bound to ordinary functions.
class ActionMenu : public wxMenu {
public:
    wxMenuItem *action(const wxString &label, std::function<void()> run, bool enabled = true);
    wxMenuItem *choice(const wxString &label, bool checked, std::function<void()> run);
    wxMenuItem *strong(const wxString &label, std::function<void()> run, bool enabled = true); // The double-click action.
    ActionMenu *submenu(const wxString &label);
    void line() { if (GetMenuItemCount()) AppendSeparator(); }
};

// The same user actions, in the same order, wherever a user can be clicked.
struct UserMenu {
    bool browse = true, message = true, hotlist = true, ignore = true, whois = true, copy = true;
};
void addUserActions(ActionMenu &menu, Client &client, Shell &shell, const Peer &peer, UserMenu parts = {});

wxString peerLabel(const Client &client, const Peer &peer);
void errorBox(wxWindow *parent, const wxString &text, const wxString &title = "IronMX");
bool askBox(wxWindow *parent, const wxString &text, const wxString &title);
wxString promptBox(wxWindow *parent, const wxString &label, const wxString &title, const wxString &value = {});
wxStaticText *label(wxWindow *parent, const wxString &text, bool bold = false);
extern const std::vector<std::pair<unsigned, const char *>> findChoices;
void automaticMenus(ActionMenu &menu, unsigned minutes, unsigned queue, std::function<void(unsigned, unsigned)> set);
wxString findLabel(unsigned minutes);
wxString queueLabel(unsigned queue);
void queueChoices(ActionMenu &menu, unsigned current, std::function<void(unsigned)> set);
void minuteChoices(ActionMenu &menu, unsigned current, std::function<void(unsigned)> set);
