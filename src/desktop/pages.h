#pragma once

#include "shell.h"

#include <wx/dialog.h>
#include <wx/panel.h>
#include <wx/splitter.h>
#include <wx/stattext.h>
#include <wx/textctrl.h>

#include <map>
#include <unordered_map>

class wxRadioButton;
class wxSpinCtrl;

// A field on a data surface: dark in Classic Dark, light in Classic Light.
wxTextCtrl *dataEntry(wxWindow *parent, const wxString &name, long style = 0);
void restyleEntry(wxTextCtrl &entry);

class NetworksView : public wxPanel {
public:
    NetworksView(wxWindow *parent, Client &client, Shell &shell);
    void refresh();
    void tick();
    void connectServer(std::int64_t id, bool ask);
    void connectAutomatic();

private:
    Client &client;
    Shell &shell;
    ClassicButton *peerTab, *napTab, *connectButton, *stopButton;
    wxPanel *peerPage, *napPage;
    Light *light;
    wxStaticText *state, *portText, *udpText, *forwardText, *name, *peers;
    wxRadioButton *primary, *secondary;
    wxStaticText *modeText, *counts;
    ClassicList *members;
    ClassicList *servers;
    ChatView *log;
    std::string shownLog, shownMode;
    std::size_t shownLines = 0;
    void showPeer(bool peer);
    void chooseMode(bool wanted);
    void showPrimary();
    std::int64_t selected() const;
    void editServer(std::int64_t id);
    void removeServer();
    void directory();
    void exchange(bool importing);
    void checkAddress();
    void renderLog();
};

class SharedView : public wxPanel {
public:
    SharedView(wxWindow *parent, Client &client, Shell &shell);
    void refresh();

private:
    Client &client;
    Shell &shell;
    ClassicList *files;
    ClassicButton *unshare, *share;
    wxStaticText *summary, *announced;
    std::uint64_t shown = 0;
    bool lit = false;
    std::map<std::string, std::size_t> loaded; // Rows of the open folders.
    void fill(const std::string &folder, std::size_t rows);
    std::string selectedFolder() const;
    void addFolder(bool media);
    void removeFolder();
    void types();
    void menu();
};

// The extension lists behind Shared File Types. Returns false when cancelled.
bool chooseFileTypes(wxWindow *parent, std::string &extensions);

class TransfersView : public wxPanel {
public:
    TransfersView(wxWindow *parent, Client &client, Shell &shell);
    void tick();
    unsigned uploading() const { return sending; }
    std::uint64_t uploadRate() const { return upRate; }
    unsigned downloading() const { return receiving; }
    std::uint64_t downloadRate() const { return downRate; }
    void clearCompleted() { client.clearCompleted(); }

private:
    Client &client;
    Shell &shell;
    wxSplitterWindow *split;
    ClassicList *down, *up;
    wxStaticText *downText, *upText;
    std::vector<ClassicButton *> chosenDown, chosenUp;
    ClassicButton *findButton, *queueButton;
    std::map<std::string, DownloadItem> downRows;
    std::map<std::string, UploadItem> upRows;
    std::vector<std::int64_t> pendingDelete; // Waiting for a running transfer to stop.
    unsigned sending = 0, receiving = 0;
    std::uint64_t upRate = 0, downRate = 0;
    std::vector<std::int64_t> groups() const;
    std::vector<UploadItem> chosenUploads() const;
    const ironmx::WpnSourceRow *sourceFor(const std::string &key, std::int64_t *group = nullptr) const;
    void each(const std::function<void(std::int64_t)> &run);
    void refreshButtons();
    void downMenu();
    void upMenu();
};

class SearchView : public wxPanel {
public:
    SearchView(wxWindow *parent, Client &client, Shell &shell);
    void openSearch(const wxString &words, bool start);
    void openBrowse(const Peer &peer);
    void tick();
    void retheme();
    void closeCurrent();
    void SetFocus() override;    // To where one types.
    TabStrip &strip() { return *tabs; }

private:
    class Results;
    class SearchTab;
    class BrowseTab;
    Client &client;
    Shell &shell;
    TabStrip *tabs;
    wxPanel *stage;
    std::map<std::string, wxPanel *> pages;
    unsigned serial = 0;
    void show(const std::string &key);
    void close(const std::string &key);
};

class ChatPages : public wxPanel {
public:
    ChatPages(wxWindow *parent, Client &client, Shell &shell);
    ~ChatPages() override;
    void tick();
    void retheme();
    void openPrivate(const Peer &peer, bool reveal);
    void networkChanged();
    void stopAll();              // Leaves and closes every channel, and keeps the tabs.
    void closeCurrent();
    void SetFocus() override;    // To where one types.
    bool attention() const { return waiting; }
    void read();                 // The page became visible.
    TabStrip &strip() { return *tabs; }

private:
    class Channels;
    class Conversation;
    class Room;
    class NapRoom;
    class Hosted;
    class Private;
    Client &client;
    Shell &shell;
    TabStrip *tabs;
    wxPanel *stage;
    Channels *channels;
    std::map<std::string, Conversation *> open;
    bool waiting = false;
    void show(const std::string &key);
    void close(const std::string &key);
    void add(const std::string &key, const wxString &title, Glyph icon, Conversation *page, bool reveal);
    void activity(const std::string &key);
    void join(const Listing &item);
    void joinTyped(const std::string &text);
    void joinRoom(ironmx::WinMxRoomEndpoint room);
    void host();
    friend class Channels;
};

class HotlistDock : public wxPanel {
public:
    HotlistDock(wxWindow *parent, Client &client, Shell &shell);
    void refresh();
private:
    Client &client;
    Shell &shell;
    ClassicList *list;
    std::map<std::string, Contact> rows;
    void menu();
    void options();
    void addUser();
};

class BandwidthView : public wxPanel {
public:
    BandwidthView(wxWindow *parent, Client &client, Shell &shell);
    void tick(); // Once a second.
    void reload();
private:
    struct Sample { double winmx = 0, opennap = 0, network = 0; };
    class Graph;
    Client &client;
    Shell &shell;
    Graph *in, *out;
    wxSpinCtrl *down, *up;
    std::array<std::uint64_t, 6> last{};
    bool primed = false;
    void apply();
};

class IgnoredWindow : public wxDialog {
public:
    IgnoredWindow(wxWindow *parent, Client &client, Shell &shell);
    void refresh();
private:
    Client &client;
    ClassicList *list;
    wxStaticText *count;
    ClassicButton *whois, *removeButton;
    std::map<std::string, Client::Ignored> rows;
    void remove();
};
