#include "pages.h"
#include "ironmx/chat_colours.h"
#include "ironmx/room_return.h"
#include "ironmx/winmx_chat.h"

#include <wx/app.h>
#include <wx/checkbox.h>
#include <wx/datetime.h>
#include <wx/dcclient.h>
#include <wx/filedlg.h>
#include <wx/msgdlg.h>
#include <wx/spinctrl.h>
#include <wx/textdlg.h>
#include <wx/translation.h>

#include <algorithm>
#include <cctype>
#include <sstream>

using namespace ironmx;
using namespace std::chrono_literals;

namespace {

using Clock = std::chrono::steady_clock;

std::string lower(std::string text)
{
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return c < 128 ? static_cast<char>(std::tolower(c)) : static_cast<char>(c); });
    return text;
}

wxString plain(const std::string &raw) { return display(plainChat(raw)); }

wxString resolveText(RoomResolve status)
{
    switch (status) {
    case RoomResolve::Offline: return _("Connect to the WinMX Peer Network before joining a channel.");
    case RoomResolve::Blocked: return _("That address is blocked or is not a public address.");
    case RoomResolve::Missing: return _("That channel is not in the list. Refresh the list, or paste the full channel name.");
    case RoomResolve::Ambiguous: return _("Several channels have that name. Pick one in the list, or paste the full channel name.");
    default: return {};
    }
}

// Channels a person saved. WinMX names are kept whole, OpenNap names per server.
std::vector<std::string> favourites(const Settings &settings)
{
    std::vector<std::string> result;
    std::istringstream input(settings.desktopLayout("chat-favorites"));
    for (std::string line; std::getline(input, line);)
        if (!line.empty())
            result.push_back(line);
    return result;
}

void saveFavourites(Settings &settings, const std::vector<std::string> &names)
{
    std::string text;
    for (const auto &name : names)
        text += name + "\n";
    settings.setDesktopLayout("chat-favorites", text);
}

void setFavourite(Settings &settings, std::int64_t server, const std::string &name, bool on)
{
    if (server) {
        settings.setOpenNapRoomFavourite(server, name, on);
        return;
    }
    auto names = favourites(settings);
    names.erase(std::remove(names.begin(), names.end(), name), names.end());
    if (on && names.size() < 100)
        names.push_back(name);
    saveFavourites(settings, names);
}

struct Stamp { const char *id; const char *label; const char *format; };
constexpr Stamp stamps[] = {{"", "None", ""}, {"hm", "[14:05]", "[%H:%M] "}, {"hms", "[14:05:09]", "[%H:%M:%S] "},
                            {"ampm", "[2:05 PM]", "[%I:%M %p] "}};

} // namespace

// ---- The channel list

class ChatPages::Channels : public wxPanel {
public:
    void focus() { entry->SetFocus(); }
    Channels(wxWindow *parent, ChatPages &pages) : wxPanel(parent), owner(pages), client(pages.client)
    {
        auto *layout = new wxBoxSizer(wxVERTICAL);
        SetSizer(layout);
        auto *first = new wxBoxSizer(wxHORIZONTAL);
        filterButton = new ClassicButton(this, _("Filter"), [this] {
            filterButton->setActive(!filterButton->active());
            render();
        });
        filterButton->setWidth(10);
        filterButton->SetToolTip(_("Show only the channels that contain the typed text"));
        first->Add(filterButton, 0, wxEXPAND | wxRIGHT, 2);
        entry = dataEntry(this, _("Channel name or filter"), wxTE_PROCESS_ENTER);
        first->Add(entry, 1, wxALIGN_CENTER_VERTICAL | wxRIGHT, 2);
        const auto small = [&](const wxString &text, std::function<void()> run) {
            auto *item = new ClassicButton(this, text, std::move(run));
            item->setWidth(10);
            first->Add(item, 0, wxEXPAND | wxRIGHT, 2);
            return item;
        };
        small(_("Join"), [this] { joinTyped(); })->SetToolTip(_("Join the channel whose name is typed here"));
        small(_("Host"), [this] { owner.host(); });
        small(_("Network"), [this] {
            ActionMenu menu;
            const auto add = [&](const wxString &text, std::int64_t id) { menu.choice(text, network == id, [this, id] { network = id; render(); }); };
            add(_("All Available Networks"), -1);
            add(_("WinMX Peer Network"), 0);
            for (const auto &[id, server] : client.servers())
                if (server.state == ConnectionState::Connected)
                    add(display(client.networkName(id)), id);
            PopupMenu(&menu);
        });
        layout->Add(first, 0, wxEXPAND | wxLEFT | wxTOP, 2);
        auto *second = new wxBoxSizer(wxHORIZONTAL);
        joinButton = new ClassicButton(this, _("Join Selected Channel"), [this] { joinSelected(); });
        second->Add(joinButton, 2, wxRIGHT, 2);
        refreshButton = new ClassicButton(this, _("Refresh List"), [this] { refresh(); });
        second->Add(refreshButton, 1, wxRIGHT, 2);
        favoriteButton = new ClassicButton(this, _("Favorites"), [this] { favoriteMenu(); });
        second->Add(favoriteButton, 1, wxRIGHT, 2);
        layout->Add(second, 0, wxEXPAND | wxLEFT | wxTOP, 2);
        list = new ClassicList(this, _("Channels"), {{_("Channel"), 300}, {_("Users"), 80, true}, {_("Topic"), 560}});
        list->setFlat(true);
        list->remember(client.settings, "cols3-channels");
        layout->Add(list, 1, wxEXPAND | wxALL, 2);
        count = label(this, "");
        layout->Add(count, 0, wxEXPAND | wxLEFT | wxBOTTOM, 4);
        list->onActivate = [this](const std::string &) { joinSelected(); };
        list->onSelect = [this] { joinButton->Enable(!list->selection().empty()); };
        list->onMenu = [this] {
            const auto keys = list->selection();
            if (keys.empty() || !rows.count(keys.front()))
                return;
            const auto item = rows.at(keys.front());
            ActionMenu menu;
            menu.strong(_("Join Channel"), [this, item] { owner.join(item); });
            menu.line();
            menu.action(_("Add To Favorites"), [this, item] { setFavourite(client.settings, item.server, item.token, true); });
            menu.action(_("Copy Channel Name"), [item] { copyToClipboard(display(item.token)); });
            menu.action(_("Copy Information"), [this] { copyToClipboard(list->copyText()); });
            PopupMenu(&menu);
        };
        entry->Bind(wxEVT_TEXT, [this](wxCommandEvent &) { if (filterButton->active()) render(); });
        entry->Bind(wxEVT_TEXT_ENTER, [this](wxCommandEvent &) { joinTyped(); });
        joinButton->Disable();
        showCount();
    }

    void add(const Listing &item)
    {
        const auto key = std::to_string(item.server) + "|" + item.token;
        rows[key] = item;
        if (matches(item))
            show(key, item);
        dirty = true;
    }

    void tick()
    {
        if (std::exchange(dirty, false))
            showCount();
        refreshButton->Enable(client.canListRooms() && wxGetUTCTimeMillis() - asked > 5000);
    }

    void networkChanged()
    {
        bool changed = false;
        for (auto it = rows.begin(); it != rows.end();) {
            const bool alive = it->second.server ? client.serverOnline(it->second.server) : client.link() == Client::Link::Online;
            changed |= !alive;
            it = alive ? std::next(it) : rows.erase(it);
        }
        if (changed)
            render();
        // The list fills by itself once, as it did in the original.
        if (client.canListRooms() && !std::exchange(filled, true))
            refresh();
        if (!client.canListRooms())
            filled = false;
        dirty = true;
    }

    void retheme() { restyleEntry(*entry); }

private:
    ChatPages &owner;
    Client &client;
    ClassicButton *filterButton, *joinButton, *refreshButton, *favoriteButton;
    wxTextCtrl *entry;
    ClassicList *list;
    wxStaticText *count;
    std::map<std::string, Listing> rows;
    std::int64_t network = -1;
    wxLongLong asked = 0;
    bool filled = false, dirty = false;

    bool matches(const Listing &item) const
    {
        if (network >= 0 && item.server != network)
            return false;
        if (!filterButton->active())
            return true;
        const auto wanted = entry->GetValue().Lower();
        return wanted.empty() || display(item.token).Lower().Contains(wanted) || plain(item.topic).Lower().Contains(wanted);
    }

    void show(const std::string &key, const Listing &item)
    {
        Cell users(item.capacity ? wxString::Format("%u / %u", item.users, item.capacity) : wxString::Format("%u", item.users), -1, item.users);
        Cell name(display(item.token) + (item.server ? "  [" + display(client.networkName(item.server)) + "]" : wxString()));
        list->set(key, {name, users, Cell(plain(item.topic))});
    }

    void render()
    {
        std::unordered_set<std::string> keep;
        for (const auto &[key, item] : rows)
            if (matches(item)) {
                keep.insert(key);
                show(key, item);
            }
        list->retain(keep);
        joinButton->Enable(!list->selection().empty());
        showCount();
    }

    void showCount()
    {
        const auto shown = list->count();
        count->SetLabel(rows.empty() && !client.canListRooms() ? _("Connect to a network to list its channels.") :
                        shown == rows.size() ? wxString::Format(_("%zu channels"), rows.size()) :
                                               wxString::Format(_("%zu of %zu channels"), shown, rows.size()));
    }

    void refresh()
    {
        if (!client.canListRooms()) {
            owner.shell.status(_("Connect to a network to list its channels."));
            return;
        }
        asked = wxGetUTCTimeMillis();
        client.listRooms();
    }

    void joinSelected()
    {
        std::vector<Listing> chosen;
        for (const auto &key : list->selection())
            chosen.push_back(rows.at(key));
        for (const auto &item : chosen)
            owner.join(item);
    }

    void joinTyped()
    {
        const auto text = utf8(entry->GetValue().Trim(true).Trim(false));
        if (!text.empty())
            owner.joinTyped(text);
    }

    void favoriteMenu()
    {
        ActionMenu menu;
        const auto keys = list->selection();
        menu.action(_("Add Selected Channel"), [this, keys] {
            for (const auto &key : keys)
                if (const auto found = rows.find(key); found != rows.end())
                    setFavourite(client.settings, found->second.server, found->second.token, true);
        }, !keys.empty());
        std::vector<Listing> saved;
        for (const auto &name : favourites(client.settings))
            saved.push_back({0, name, 0, 0, {}, {}});
        for (const auto &room : client.settings.roomFavourites())
            saved.push_back({0, room.room, 0, 0, {}, room});
        for (const auto &[id, server] : client.servers())
            for (const auto &name : client.settings.openNapRoomFavourites(id))
                saved.push_back({id, name, 0, 0, {}, {}});
        const auto title = [this](const Listing &item) {
            return display(item.token) + (item.server ? "  [" + display(client.networkName(item.server)) + "]" : wxString());
        };
        if (!saved.empty()) {
            menu.line();
            for (const auto &item : saved)
                menu.action(title(item), [this, item] { owner.join(item); });
            menu.line();
            auto *removing = menu.submenu(_("Remove"));
            for (const auto &item : saved)
                removing->action(title(item), [this, item] {
                    if (item.local)
                        client.settings.removeRoomFavourite(*item.local);
                    else
                        setFavourite(client.settings, item.server, item.token, false);
                });
        }
        favoriteButton->popup(menu);
    }
};

// ---- One conversation: a channel, a hosted channel or a private message

class ChatPages::Conversation : public wxPanel {
public:
    Conversation(wxWindow *parent, ChatPages &pages, std::string where, std::string with, bool people)
        : wxPanel(parent), owner(pages), client(pages.client), shell(pages.shell), scope(std::move(where)), conversation(std::move(with))
    {
        auto *layout = new wxBoxSizer(wxVERTICAL);
        SetSizer(layout);
        head = new wxPanel(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxBORDER_NONE | wxFULL_REPAINT_ON_RESIZE);
        head->SetBackgroundStyle(wxBG_STYLE_PAINT);
        head->SetName(_("Channel title and topic"));
        head->Bind(wxEVT_PAINT, [this](wxPaintEvent &) {
            wxPaintDC dc(head);
            const auto area = head->GetClientRect();
            dc.SetBackground(wxBrush(ink(Chrome)));
            dc.Clear();
            drawBevel(dc, area, true);
            dc.SetFont(classicFont(true));
            dc.SetTextForeground(ink(ChromeInk));
            dc.DrawText(fitText(dc, title, area.width - FromDIP(8)), FromDIP(4), FromDIP(3));
            dc.SetFont(classicFont());
            int x = FromDIP(6);
            const int y = FromDIP(5) + dc.GetCharHeight();
            for (const auto &run : topic) {
                dc.SetTextForeground(inkOn(run.colour, ink(Chrome)));
                const auto text = fitText(dc, run.text, area.width - x - FromDIP(6));
                dc.DrawText(text, x, y);
                x += dc.GetTextExtent(text).x;
                if (x > area.width)
                    break;
            }
        });
        wxClientDC measure(head);
        measure.SetFont(classicFont(true));
        head->SetMinSize(wxSize(-1, 2 * measure.GetCharHeight() + FromDIP(10)));
        layout->Add(head, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 2);
        if (people) {
            auto *split = new wxSplitterWindow(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxSP_LIVE_UPDATE | wxSP_3DSASH);
            log = new ChatView(split, _("Conversation"));
            roster = new ClassicList(split, _("Users in this channel"), {{_("User"), 145}, {_("Files"), 42, true}, {_("Speed"), 62}});
            roster->setFlat(true);
            roster->remember(client.settings, "cols3-roster");
            roster->sortBy(0, true);
            long width = FromDIP(275);
            display(client.settings.desktopLayout("split-roster")).ToLong(&width);
            split->SetSashGravity(1.0);
            split->SetMinimumPaneSize(FromDIP(80));
            split->SplitVertically(log, roster, -static_cast<int>(width));
            split->Bind(wxEVT_SPLITTER_SASH_POS_CHANGED, [this, split](wxSplitterEvent &event) {
                if (split->GetClientSize().x > event.GetSashPosition())
                    client.settings.setDesktopLayout("split-roster", std::to_string(split->GetClientSize().x - event.GetSashPosition()));
                event.Skip();
            });
            layout->Add(split, 1, wxEXPAND | wxALL, 2);
            roster->onMenu = [this] { rosterMenu(); };
            roster->onActivate = [this](const std::string &) { if (const auto peer = chosen()) shell.messageUser(*peer); };
        } else {
            log = new ChatView(this, _("Conversation"));
            layout->Add(log, 1, wxEXPAND | wxALL, 2);
        }
        log->onMenu = [this] { transcriptMenu(); };
        auto *foot = new wxBoxSizer(wxHORIZONTAL);
        entry = dataEntry(this, _("Message"), wxTE_PROCESS_ENTER);
        entry->Bind(wxEVT_TEXT_ENTER, [this](wxCommandEvent &) { submit(); });
        entry->Bind(wxEVT_KEY_DOWN, [this](wxKeyEvent &event) {
            const int key = event.GetKeyCode();
            if ((key == WXK_UP || key == WXK_DOWN) && !typed.empty()) { // Earlier lines, newest first.
                recall = std::clamp(recall + (key == WXK_UP ? 1 : -1), 0, static_cast<int>(typed.size()));
                entry->SetValue(recall ? typed[typed.size() - static_cast<std::size_t>(recall)] : wxString());
                entry->SetInsertionPointEnd();
            } else if (key == WXK_TAB && roster && !event.HasAnyModifiers() && complete()) {
            } else {
                event.Skip();
            }
        });
        foot->Add(entry, 1, wxALIGN_CENTER_VERTICAL | wxRIGHT, 2);
        if (people) {
            commands = new ClassicButton(this, _("Commands"), [this] {
                ActionMenu menu;
                commandMenu(menu);
                commands->popup(menu);
            });
            foot->Add(commands, 0, wxEXPAND | wxRIGHT, 2);
        }
        foot->Add(new ClassicButton(this, people ? _("Exit Channel") : _("Close"), [this] { owner.close(key); }), 0, wxEXPAND);
        layout->Add(foot, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 2);
        long limit = 500;
        display(client.settings.desktopLayout("chat-backscroll")).ToLong(&limit);
        log->setLimit(static_cast<std::size_t>(std::clamp(limit, 100l, 1000l)));
        if (client.settings.load().chatHistory)
            for (const auto &line : client.settings.chatLines(scope, conversation))
                log->append({{display(line), ChatNoteInk}});
    }

    virtual void tick() {}
    virtual void leave() {}
    virtual void networkChanged() {}
    virtual bool active() const = 0;
    virtual bool shows(const std::string &) const { return false; } // The channel with this full name is hosted here.

    void retheme()
    {
        restyleEntry(*entry);
        head->Refresh();
    }
    void focus() { entry->SetFocus(); }
    std::string key;

protected:
    ChatPages &owner;
    Client &client;
    Shell &shell;
    const std::string scope, conversation;
    ChatView *log;
    ClassicList *roster = nullptr;
    wxTextCtrl *entry;
    std::map<std::string, Peer> people; // By roster row.

    virtual void send(const wxString &text) = 0;
    virtual void commandMenu(ActionMenu &) {}
    virtual void operatorMenu(ActionMenu &, const Peer &) {}

    void setHead(const wxString &text) { title = text; head->Refresh(); }
    void setTopic(const std::string &raw) { topic = chatText(raw, ChromeInk);
        for (auto &run : topic)
            if (run.colour == ChatCode + 1) // Back to ordinary text, which is dark on the grey header.
                run.colour = ChromeInk;
        head->SetToolTip(plain(raw)); head->Refresh(); }

    void write(std::vector<Run> runs, bool keep = false)
    {
        wxString line;
        for (const auto &run : runs)
            line += run.text;
        const auto id = client.settings.desktopLayout("chat-stamps");
        for (const auto &stamp : stamps)
            if (*stamp.id && id == stamp.id)
                runs.insert(runs.begin(), {wxDateTime::Now().Format(stamp.format), ChatNoteInk});
        log->append(std::move(runs));
        if (keep) {
            if (client.settings.load().chatHistory)
                client.settings.saveChatLine(scope, conversation, utf8(line));
            owner.activity(key);
        }
    }
    void note(const wxString &text, int colour = ChatNoteInk) { write({{text, colour}}); }

    void say(const std::string &name, const std::string &text, bool action)
    {
        std::vector<Run> runs;
        if (action)
            runs.push_back({"* ", ChatActionInk});
        for (auto &run : chatText(name, action ? ChatActionInk : ChatNameInk))
            runs.push_back(std::move(run));
        runs.push_back({action ? " " : ": ", action ? ChatActionInk : ChatNameInk});
        for (auto &run : chatText(text, action ? ChatActionInk : ChatInk))
            runs.push_back(std::move(run));
        write(std::move(runs), true);
    }

    void prefixed(const wxString &prefix, const std::string &text, int colour)
    {
        std::vector<Run> runs{{prefix, colour}};
        for (auto &run : chatText(text, colour))
            runs.push_back(std::move(run));
        write(std::move(runs));
    }

    void person(const std::string &name, const std::string &id, int line, std::uint32_t files, int rank = -1)
    {
        if (people.size() >= 2048 && !people.count(name))
            return;
        people[name] = {server(), name, id};
        auto shown = chatText(name, Text);
        if (rank == 1 || rank == 2) // Operators have @ before the name, and people with voice have +.
            shown.insert(shown.begin(), {rank == 1 ? "@" : "+", Text});
        std::vector<Cell> cells{Cell(std::move(shown))};
        cells.push_back(Cell(wxString::Format("%u", files), -1, files));
        cells.push_back(line >= 0 ? Cell(lineName(line), lineInk(line), line) : Cell(""));
        roster->set(name, std::move(cells));
    }
    void unperson(const std::string &name)
    {
        people.erase(name);
        roster->remove(name);
    }
    void emptyRoom()
    {
        people.clear();
        roster->clear();
    }
    virtual std::int64_t server() const { return 0; }

    // Hosts often leave the number out of the name in front of a line. Only one user can be meant.
    Peer author(const std::string &name) const
    {
        if (const auto exact = people.find(name); exact != people.end())
            return exact->second;
        const Peer *found = nullptr;
        for (const auto &[full, peer] : people)
            if (full.size() == name.size() + 6 && full[name.size()] == '_' && full.compare(0, name.size(), name) == 0) {
                if (found)
                    return {server(), name, {}};
                found = &peer;
            }
        return found ? *found : Peer{server(), name, {}};
    }

    void fill(const wxString &command, bool complete)
    {
        entry->SetValue(command);
        entry->SetInsertionPointEnd();
        if (complete)
            submit();
        else
            entry->SetFocus();
    }

    void localMenu(ActionMenu &menu)
    {
        menu.action(_("Clear Window"), [this] { log->clear(); });
        auto *time = menu.submenu(_("Time Stamps"));
        const auto now = client.settings.desktopLayout("chat-stamps");
        for (const auto &stamp : stamps)
            time->choice(*stamp.id ? wxString(stamp.label) : _("None"), now == stamp.id, [this, id = stamp.id] {
                client.settings.setDesktopLayout("chat-stamps", id); });
        auto *scroll = menu.submenu(_("Backscroll Limit"));
        for (const std::size_t lines : {100u, 300u, 500u, 1000u})
            scroll->choice(wxString::Format("%zu", lines), log->limit() == lines, [this, lines] {
                client.settings.setDesktopLayout("chat-backscroll", std::to_string(lines));
                for (auto &[name, page] : owner.open)
                    page->log->setLimit(lines);
            });
    }

    void transcriptMenu()
    {
        ActionMenu menu;
        menu.action(_("Copy"), [this] { log->copy(); }, !log->selectedText().empty());
        menu.action(_("Copy All"), [this] { copyToClipboard(log->text()); });
        menu.line();
        localMenu(menu);
        PopupMenu(&menu);
    }

    std::optional<Peer> chosen() const
    {
        const auto keys = roster ? roster->selection() : std::vector<std::string>{};
        if (keys.size() != 1 || !people.count(keys.front()))
            return {};
        return people.at(keys.front());
    }

private:
    friend class ChatPages;
    wxPanel *head;
    ClassicButton *commands = nullptr;
    wxString title;
    std::vector<Run> topic;
    std::vector<wxString> typed;
    int recall = 0;

    void submit()
    {
        const auto text = entry->GetValue();
        if (text.empty())
            return;
        if (typed.empty() || typed.back() != text)
            typed.push_back(text);
        if (typed.size() > 50)
            typed.erase(typed.begin());
        recall = 0;
        const auto word = text.BeforeFirst(' ').Lower();
        if (word == "/clr" || word == "/clear") {
            log->clear();
            entry->Clear();
        } else if (word == "/channelname") {
            note(title);
            entry->Clear();
        } else {
            send(text);
        }
    }

    bool complete()
    {
        const auto text = entry->GetValue();
        const auto word = text.AfterLast(' ');
        if (word.empty())
            return false;
        wxString match;
        for (const auto &[name, peer] : people)
            if (const auto shown = plain(name); shown.Lower().StartsWith(word.Lower())) {
                if (!match.empty())
                    return true; // Several people fit, so nothing is guessed.
                match = shown;
            }
        if (match.empty())
            return false;
        entry->SetValue(text.Left(text.length() - word.length()) + match + " ");
        entry->SetInsertionPointEnd();
        return true;
    }

    void rosterMenu()
    {
        const auto keys = roster->selection();
        if (keys.empty())
            return;
        ActionMenu menu;
        if (const auto peer = chosen()) {
            operatorMenu(menu, *peer);
            menu.line();
            addUserActions(menu, client, shell, *peer);
        } else {
            menu.action(_("Ignore Selected Users"), [this, keys] {
                for (const auto &name : keys)
                    if (const auto found = people.find(name); found != people.end())
                        client.setIgnored(found->second, true);
            });
        }
        PopupMenu(&menu);
    }
};

// ---- A WinMX channel

class ChatPages::Room : public Conversation {
public:
    Room(wxWindow *parent, ChatPages &pages, WinMxRoomEndpoint endpoint)
        : Conversation(parent, pages, "wpn-room:" + lower(endpoint.room), endpoint.room, true), room(std::move(endpoint))
    {
        static unsigned rooms = 0;
        number = ++rooms;
        plan.begin(room.room);
        hold = client.settings.desktopLayout("chat-hold") != "0";
        connect();
    }
    ~Room() override { if (link) link->disconnect(); }

    bool active() const override { return connecting || (link && link->joined()); }
    bool here() const { return active() || again; }
    const WinMxRoomEndpoint &endpoint() const { return room; }

    void rejoin()
    {
        if (active())
            return;
        const auto next = client.resolveRoom(room.room);
        if (next.status != RoomResolve::Found) {
            note(resolveText(next.status), ChatServerInk);
            return;
        }
        room = *next.room;
        again.reset();
        redirected = false;
        plan.begin(room.room);
        connect();
    }

    void leave() override
    {
        stay();
        if (link)
            link->disconnect();
    }

    void tick() override
    {
        if (again)
            comeBack();
        if (!link)
            return;
        const auto events = link->drain();
        for (const auto &event : events)
            if (!apply(event))
                break; // A redirect replaced the connection.
        if (parted && !hold)
            owner.close(key);
    }

private:
    using Kind = RoomEvent::Kind;
    WinMxRoomEndpoint room;
    std::unique_ptr<FixtureChatClient> link;
    RoomReturn plan;
    std::optional<Clock::time_point> again; // When we go back by ourselves.
    Clock::time_point offlineSince{}, removedAt{}, spokeAt{}, started{};
    long shown = -1;                        // The seconds in the head.
    unsigned number = 0;                    // Stands for the channel in the log.
    std::string self;                       // Our name in the channel, which the host can change.
    bool connecting = false, parted = false, hold = true, redirected = false;

    void record(const std::string &text) const { client.noteChat("Channel " + std::to_string(number) + ": " + text); }

    void stay() // No more attempts.
    {
        if (!again)
            return;
        again.reset();
        parted = true;
        setHead(wxString::Format(_("%s on WinMX Peer Network"), display(room.room)));
    }

    // Counts down in the head, then tries. Without the network there is nothing to try yet.
    void comeBack()
    {
        const auto now = Clock::now();
        if (now < *again) {
            const auto left = static_cast<long>(std::chrono::ceil<std::chrono::seconds>(*again - now).count());
            if (std::exchange(shown, left) != left)
                setHead(wxString::Format(_("%s - connection lost. Trying again in %ld seconds (%u of %u)"), display(roomStem(room.room)), left, plan.attempt(), RoomReturn::most));
            return;
        }
        const auto next = client.resolveRoom(room.room);
        if (next.status == RoomResolve::Offline && client.linkWanted()) {
            if (offlineSince == Clock::time_point{}) {
                offlineSince = now;
                note(_("Waiting for the WinMX Peer Network before returning to the channel."), ChatServerInk);
            }
            if (now - offlineSince < 15min) {
                again = now + 5s;
                return;
            }
        }
        offlineSince = {};
        stay();
        if (next.status != RoomResolve::Found) {
            note(resolveText(next.status), ChatServerInk);
            record("gave up, the network is offline or the address is blocked");
            return;
        }
        room = *next.room;
        record("attempt " + std::to_string(plan.attempt()) + " of " + std::to_string(RoomReturn::most));
        connect();
    }

    void connect()
    {
        setHead(wxString::Format(_("%s on WinMX Peer Network"), display(room.room)));
        started = Clock::now();
        removedAt = spokeAt = {};
        self = room.assignedName;
        link = std::make_unique<FixtureChatClient>(RoomTransport::Native);
        connecting = link->connect(room, room.assignedName);
        parted = false;
        emptyRoom();
        note(connecting ? wxString::Format(_("Connecting to %s..."), display(room.room)) : _("This channel cannot be opened from here."), ChatServerInk);
    }

    std::int64_t server() const override { return 0; }

    // Who wrote a line that the server already formatted, when it names one person here.
    std::string speaker(const std::string &raw) const
    {
        const auto text = plainChat(raw);
        std::string found;
        for (const auto &[name, peer] : people) {
            const auto who = plainChat(name);
            if (text.compare(0, who.size(), who) == 0 && text.size() > who.size() && (text[who.size()] == ':' || text[who.size()] == ' ') && who.size() > found.size())
                found = name;
            if (text.size() > who.size() + 2 && text[0] == '<' && text.compare(1, who.size(), who) == 0 && text[who.size() + 1] == '>')
                found = name;
        }
        return found;
    }

    // What a reader needs to know. The words of the system come after it.
    wxString reason(const RoomEvent &event) const
    {
        const auto error = link->stats().error;
        const auto detail = error ? " (" + display(std::system_category().message(error)) + ")" : wxString();
        switch (event.end) {
        case RoomEnd::Left: return _("You have left the channel.");
        case RoomEnd::Closed: return _("The channel's host closed the connection.");
        case RoomEnd::Lost: return _("The connection to the channel broke") + detail + ".";
        case RoomEnd::Silent: return _("The channel's host has not been heard for six minutes.");
        case RoomEnd::Refused: return redirected ? _("The channel you were sent to did not let you in. It may be full, or not take redirected users.") :
                                      _("The channel did not let you in. It may be full, your name may be in use there, or you may be banned.");
        case RoomEnd::Unreachable: return (redirected ? _("The channel you were sent to cannot be reached") : _("The channel's host cannot be reached")) + detail + ".";
        default: return display(event.text);
        }
    }

    void finished(const RoomEvent &event)
    {
        const auto now = Clock::now();
        const auto recent = [&](Clock::time_point at, Clock::duration time) { return at != Clock::time_point{} && now - at < time; };
        const bool removed = recent(removedAt, 10s);
        const auto wait = plan.ended(event.end, removed, recent(spokeAt, 30s), now);
        const bool wanted = client.settings.desktopLayout("chat-reconnect") != "0";
        const auto now_ = link->stats();
        const char *ends[] = {"ended", "left by the user", "closed by the host", "connection lost", "host silent", "not let in", "host not reachable", "unreadable data"};
        record(std::string(removed ? "removed by the host" : ends[static_cast<int>(event.end)]) + " after " + std::to_string(now_.seconds) + " s. Last heard " +
               std::to_string(now_.silentSeconds) + " s before. Messages in " + std::to_string(now_.framesIn) + ", out " + std::to_string(now_.framesOut) +
               ". Signs of life in " + std::to_string(now_.keepalivesIn) + ", out " + std::to_string(now_.keepalivesOut) + ". Unknown messages " + std::to_string(now_.ignored) +
               (now_.error ? ". System error " + std::to_string(now_.error) : "") + (wait && wanted ? ". Next attempt in " + std::to_string(wait->count()) + " s" : "") + ".");
        connecting = false;
        emptyRoom();
        note(removed ? _("You were removed from the channel.") : reason(event), ChatServerInk);
        if (wait && wanted) {
            again = now + *wait;
            shown = -1;
            note(wxString::Format(_("IronMX tries to return in %d seconds. Part Channel in the Commands menu stops that."), static_cast<int>(wait->count())), ChatServerInk);
            return;
        }
        if (plan.attempt() && !removed && event.end != RoomEnd::Left)
            note(_("IronMX does not try any further. Choose Join Channel from the Commands menu."), ChatServerInk);
        parted = true;
    }

    bool apply(const RoomEvent &event)
    {
        switch (event.kind) {
        case Kind::Joined:
            connecting = false;
            plan.entered(Clock::now());
            record("joined after " + std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started).count()) + " ms" + (redirected ? ", redirected" : "") + ".");
            note(wxString::Format(_("You have joined %s."), display(room.room)), ChatServerInk);
            break;
        case Kind::Status:
            if (event.end != RoomEnd::None)
                finished(event);
            break;
        case Kind::User:
            person(event.name, event.peerId, event.line, event.files, event.rank);
            if (event.entered)
                write([&] {
                    auto runs = chatText(event.name, ChatEnteredInk);
                    runs.push_back({wxString::Format(_(" (%u files) has entered"), event.files), ChatEnteredInk});
                    return runs;
                }());
            break;
        case Kind::Left: {
            const bool present = people.count(event.name);
            if (event.name == self) // The host tells everybody, then closes our connection.
                removedAt = Clock::now();
            unperson(event.name);
            if (present)
                write([&] {
                    auto runs = chatText(event.name, ChatLeftInk);
                    runs.push_back({_(" has left"), ChatLeftInk});
                    return runs;
                }());
            break;
        }
        case Kind::Rename: {
            const auto before = people.count(event.name) ? people.at(event.name) : Peer{};
            unperson(event.name);
            person(event.text, event.peerId.empty() ? before.id : event.peerId, event.line, event.files, event.rank);
            if (event.name == self)
                self = event.text;
            if (event.name != event.text) // Else only the rank or the line changed.
                note(plain(event.name) + _(" is now ") + plain(event.text), ChatEnteredInk);
            break;
        }
        case Kind::Topic:
            setTopic(event.text);
            prefixed(_("Topic: "), event.text, ChatTopicInk);
            break;
        case Kind::Motd:
            prefixed("", event.text, ChatMotdInk);
            break;
        case Kind::Redirect:
            return follow(event.text);
        case Kind::Channel:
            note(_("Channel renamed to ") + display(event.text), ChatServerInk);
            // Whoever comes back needs the new name. The host's address stays.
            if (roomToken(event.text) || room.room.size() < 13) {
                if (roomToken(event.text))
                    room.room = event.text;
            } else {
                room.room = event.text + room.room.substr(room.room.size() - 13);
            }
            setHead(wxString::Format(_("%s on WinMX Peer Network"), display(room.room)));
            owner.tabs->setTitle(key, display(roomStem(room.room)));
            break;
        case Kind::Message: case Kind::Action: {
            if (!client.ignored(author(event.name)))
                say(event.name, event.text, event.kind == Kind::Action);
            break;
        }
        case Kind::Formatted: {
            if (tellsRemoval(event.text, self))
                removedAt = Clock::now();
            const auto name = speaker(event.text);
            if (!name.empty() && client.ignored(people.at(name)))
                break;
            write(chatText(event.text, ChatInk), true);
            break;
        }
        case Kind::Server: case Kind::Admin:
            if (tellsRemoval(event.text, self))
                removedAt = Clock::now();
            prefixed(event.name.empty() || event.name == ">" ? wxString() : plain(event.name) + " ", event.text, ChatServerInk);
            break;
        case Kind::Notice: // Protocol detail, of no use to a reader.
            break;
        }
        return true;
    }

    bool follow(const std::string &target)
    {
        const auto stop = [&](const wxString &text, const std::string &outcome) {
            record("redirect not followed, " + outcome + ".");
            note(text, ChatServerInk);
            again.reset();
            if (link)
                link->disconnect();
            return true;
        };
        if (target.empty())
            return stop(_("The channel sent you elsewhere, but its destination cannot be read."), "no destination");
        note(_("Channel redirecting to ") + display(target), ChatServerInk);
        auto next = client.resolveRoom(target);
        if (next.status == RoomResolve::Offline && room.communityRules) { // Our own connection can be on its way back just now.
            next.room = communityRoom(target, room.communityRules, room.assignedName);
            next.status = next.room ? RoomResolve::Found : RoomResolve::Blocked;
            if (next.room) {
                next.room->primary = room.primary;
                next.room->lineType = room.lineType;
                next.room->sharedFiles = room.sharedFiles;
            }
        }
        if (next.status != RoomResolve::Found)
            return stop(resolveText(next.status), next.status == RoomResolve::Blocked ? "address blocked or not public" : "channel not known");
        for (const auto &[other, page] : owner.open) {
            const auto *same = dynamic_cast<Room *>(page);
            if (page != this && (page->shows(next.room->room) || (same && same->here() && lower(same->room.room) == lower(next.room->room))))
                return stop(_("You are in that channel already."), "already there");
        }
        switch (plan.redirect(next.room->room, Clock::now())) {
        case RoomReturn::Hop::Loop: return stop(_("Stopped. This redirect returns to a channel already visited."), "a loop");
        case RoomReturn::Hop::TooMany: return stop(_("Stopped after three redirects."), "more than three in a row");
        case RoomReturn::Hop::Go: break;
        }
        record("redirect followed.");
        link->disconnect();
        const auto before = room.room;
        const auto generation = room.generation;
        room = *next.room;
        room.generation = generation;
        room.arrivedByRedirect = true; // A 3.31 connection has no message for it.
        room.redirectedFrom = before;
        redirected = true;
        connect();
        owner.tabs->setTitle(key, display(roomStem(room.room)));
        return false;
    }

    void send(const wxString &text) override
    {
        if (again) {
            note(_("Not connected at the moment. IronMX tries to return to the channel."), ChatServerInk);
            return;
        }
        if (!link || !link->joined()) {
            note(_("You are not in this channel. Choose Join Channel from the Commands menu."), ChatServerInk);
            return;
        }
        const auto value = utf8(text);
        const bool action = value.rfind("/me ", 0) == 0 || value.rfind("/action ", 0) == 0 || value.rfind("/emote ", 0) == 0;
        bool sent = false;
        if (room.generation == WinMxChatGeneration::V353 && value[0] == '/')
            sent = link->sendCommand(action ? "/action " + value.substr(value.find(' ') + 1) : value);
        else
            sent = action ? link->sendAction(value.substr(value.find(' ') + 1)) : link->send(value);
        if (sent) {
            entry->Clear();
            spokeAt = Clock::now();
        } else {
            note(_("That line is too long or cannot be sent."), ChatServerInk);
        }
    }

    // The commands of the published room guide. The room decides who may use them.
    void commandMenu(ActionMenu &menu) override
    {
        const auto put = [this](ActionMenu &target, const char *text) {
            const std::string command = text;
            const auto argument = command.find(' ');
            target.action(wxString::FromUTF8(command), [this, command, argument] {
                fill(argument == command.npos ? wxString(command) : wxString(command.substr(0, argument + 1)), argument == command.npos); }, link && link->joined());
        };
        put(menu, "/action <text>");
        menu.line();
        auto *config = menu.submenu(_("Admin Channel Config Commands"));
        for (const char *item : {"/setchannelname <channel>", "/topic <topic>", "/setmotd <motd text>", "/motd", "/limit <maxusers>", "/setchannelvisible <0-1>",
                                 "", "/kickall", "/redirect <channel>", "/allowincomingredirect <0-1>", "", "/watchcmds [<minlevel> <maxlevel>]"})
            if (*item) put(*config, item); else config->line();
        auto *level = menu.submenu(_("Admin Level and Login Commands"));
        for (const char *item : {"/login <password>", "/level", "/level <user>", "", "/setuserlevel <user> <level>", "/setdeflevel <level>", "/setvoicelevel <level>",
                                 "", "/mklogin <level> <password>", "/rmlogin <password>", "/lslogin", "/clearlogins"})
            if (*item) put(*level, item); else level->line();
        auto *kick = menu.submenu(_("Admin Kick/Ban Commands"));
        for (const char *item : {"/kick <user>", "/ban <user> [<minutes>]", "/kickban <user> [<minutes>]", "/unban <user>", "", "/listbans", "/clearbans", "",
                                 "/opmsg <message>"})
            if (*item) put(*kick, item); else kick->line();
        menu.line();
        menu.choice(_("Hold Window Open After Part"), hold, [this] {
            hold = !hold;
            client.settings.setDesktopLayout("chat-hold", hold ? "1" : "0");
        });
        const bool back = client.settings.desktopLayout("chat-reconnect") != "0"; // For all channels.
        menu.choice(_("Return After a Lost Connection"), back, [this, back] {
            client.settings.setDesktopLayout("chat-reconnect", back ? "0" : "1");
            if (back)
                stay();
        });
        menu.action(_("Join Channel"), [this] { rejoin(); }, !active());
        menu.action(_("Part Channel"), [this] {
            if (again)
                note(_("You have left the channel."), ChatServerInk);
            leave();
        }, here());
        menu.line();
        menu.action(_("Add To Favorite Channels"), [this] {
            if (room.communityRules)
                setFavourite(client.settings, 0, room.room, true);
            else
                client.settings.saveRoomFavourite(room);
            shell.status(_("Added to Favorites."));
        });
        menu.action(_("Copy Channel Name"), [this] { copyToClipboard(display(room.room)); });
        menu.line();
        localMenu(menu);
        menu.line();
        menu.action(_("Help..."), [this] { shell.openSettings("help-chat"); });
    }

    void operatorMenu(ActionMenu &menu, const Peer &peer) override
    {
        const auto who = plain(peer.name);
        const auto put = [&](const wxString &text, const wxString &command) {
            menu.action(text, [this, line = command + " " + who] { send(line); }, link && link->joined() && room.generation == WinMxChatGeneration::V353);
        };
        put(_("Kick Now"), "/kick");
        put(_("Kick+Ban Now"), "/kickban");
        put(_("Ban Now"), "/ban");
        put(_("Unban Now"), "/unban");
    }
};

// ---- An OpenNap channel

class ChatPages::NapRoom : public Conversation {
public:
    NapRoom(wxWindow *parent, ChatPages &pages, std::int64_t id, std::string name)
        : Conversation(parent, pages, "opennap:" + std::to_string(id), name, true), home(id), channel(std::move(name))
    {
        setHead(wxString::Format(_("%s on %s"), display(channel), display(client.networkName(home))));
        rejoin();
    }

    bool active() const override { return joined; }
    void leave() override { if (client.serverOnline(home)) client.servers().at(home).session->leaveRoom(channel); joined = false; }

    void rejoin()
    {
        if (!client.serverOnline(home) || !client.servers().at(home).session->joinRoom(channel))
            note(_("Connect to this server before joining its channels."), ChatServerInk);
        else
            note(wxString::Format(_("Joining %s..."), display(channel)), ChatServerInk);
    }

    void event(const NapEvent &event)
    {
        using Kind = NapEvent::Kind;
        switch (event.kind) {
        case Kind::Joined:
            joined = true;
            emptyRoom();
            note(wxString::Format(_("You have joined %s."), display(channel)), ChatServerInk);
            break;
        case Kind::Parted: case Kind::State:
            if (std::exchange(joined, false))
                note(event.kind == Kind::State ? _("The server connection closed.") : _("You have left the channel."), ChatServerInk);
            emptyRoom();
            break;
        case Kind::Topic:
            setTopic(event.message);
            prefixed(_("Topic: "), event.message, ChatTopicInk);
            break;
        case Kind::UserJoined:
            person(event.peer, {}, event.lineType, static_cast<std::uint32_t>(event.files));
            if (event.flag)
                note(plain(event.peer) + wxString::Format(_(" (%llu files) has entered"), static_cast<unsigned long long>(event.files)), ChatEnteredInk);
            break;
        case Kind::UserLeft:
            unperson(event.peer);
            note(plain(event.peer) + _(" has left"), ChatLeftInk);
            break;
        case Kind::PublicMessage: case Kind::Action:
            if (event.peer.empty())
                prefixed("", event.message, ChatServerInk);
            else
                say(event.peer, event.message, event.kind == Kind::Action);
            break;
        default:
            break;
        }
    }

    const std::int64_t home;
    const std::string channel;

private:
    bool joined = false;
    std::int64_t server() const override { return home; }

    void send(const wxString &text) override
    {
        if (!joined) {
            note(_("You are not in this channel. Choose Join Channel from the Commands menu."), ChatServerInk);
            return;
        }
        auto &session = *client.servers().at(home).session;
        const auto value = utf8(text);
        const bool action = value.rfind("/me ", 0) == 0 || value.rfind("/action ", 0) == 0;
        if (value[0] == '/' && !action) {
            note(_("OpenNap channels only know /me and /action here."), ChatServerInk);
            return;
        }
        if (action ? session.sendAction(channel, legacyWire(value.substr(value.find(' ') + 1))) : session.sendMessage(channel, legacyWire(value)))
            entry->Clear();
        else
            note(_("That line is too long or cannot be sent."), ChatServerInk);
    }

    void commandMenu(ActionMenu &menu) override
    {
        menu.action("/action <text>", [this] { fill("/action ", false); }, joined);
        menu.line();
        menu.action(_("Join Channel"), [this] { rejoin(); }, !joined);
        menu.action(_("Part Channel"), [this] { leave(); emptyRoom(); note(_("You have left the channel."), ChatServerInk); }, joined);
        menu.line();
        menu.action(_("Add To Favorite Channels"), [this] { setFavourite(client.settings, home, channel, true); shell.status(_("Added to Favorites.")); });
        menu.action(_("Copy Channel Name"), [this] { copyToClipboard(display(channel)); });
        menu.line();
        localMenu(menu);
    }
};

// ---- A channel hosted on this computer

class ChatPages::Hosted : public Conversation {
public:
    Hosted(wxWindow *parent, ChatPages &pages, const RoomHostConfig &config)
        : Conversation(parent, pages, "hosted", config.room, true), host(RoomTransport::Native), topicText(config.topic), motdText(config.motd)
    {
        if (config.self) {
            host.open(config);
            listed = true;
            self = config.self->name;
            base = config.room;
            capacity = config.capacity;
            setHead(wxString::Format(_("Hosting %s on WinMX Peer Network"), display(config.room)));
            note(_("Everybody on the network can find and join this channel."), ChatServerInk);
        } else {
            const auto port = host.start(config); // Throws when the port is taken.
            setHead(wxString::Format(_("Hosting %s on this computer"), display(config.room)));
            note(wxString::Format(_("Listening on 127.0.0.1:%u. Only programs on this computer can join."), static_cast<unsigned>(port)), ChatServerInk);
        }
        running = true;
        setTopic(topicText);
    }
    ~Hosted() override { host.stop(); }

    bool active() const override { return running; }
    bool onNetwork() const { return running && listed; }
    bool shows(const std::string &name) const override { return onNetwork() && !token.empty() && lower(name) == lower(token); }
    void leave() override
    {
        if (onNetwork())
            client.announceRoom({});
        host.stop();
    }

    // Keeps the announcement right. The channel lives through a short break of the connection.
    void tend()
    {
        if (!onNetwork())
            return;
        if (!client.linkWanted() || (client.link() == Client::Link::Online && !client.primaryStatus())) {
            if (client.linkWanted())
                note(_("There is no primary connection any more, so the channel has to close."), ChatServerInk);
            leave();
            return;
        }
        const auto now = client.roomSelf();
        if (!now) {
            announced.clear();
            return;
        }
        if (now->name != self) {
            self = now->name;
            host.setSelf(*now);
        }
        const auto next = self + '\n' + topicText + '\n' + std::to_string(host.users());
        if (next == announced || !host.users())
            return;
        announced = next;
        client.announceRoom(PrimaryRoom{base, topicText, host.users(), capacity, 0}, host.calls());
    }

    void tick() override
    {
        tend();
        using Kind = RoomEvent::Kind;
        for (const auto &event : host.drain())
            switch (event.kind) {
            case Kind::User:
                person(event.name, event.peerId, event.line, event.files, event.rank);
                if (event.entered)
                    note(plain(event.name) + _(" has entered"), ChatEnteredInk);
                if (event.rank == 1 && event.peerId.size() == 12) // Ourselves. The address is part of the channel's name.
                    showToken(event.peerId);
                break;
            case Kind::Left:
                unperson(event.name);
                note(plain(event.name) + _(" has left"), ChatLeftInk);
                break;
            case Kind::Rename:
                unperson(event.name);
                person(event.text, event.peerId, event.line, event.files, event.rank);
                if (event.name != event.text)
                    note(plain(event.name) + _(" is now ") + plain(event.text), ChatEnteredInk);
                if (event.rank == 1 && event.peerId.size() == 12)
                    showToken(event.peerId);
                break;
            case Kind::Message: case Kind::Action:
                say(event.name, event.text, event.kind == Kind::Action);
                break;
            case Kind::Topic:
                setTopic(topicText = event.text);
                prefixed(_("Topic: "), event.text, ChatTopicInk);
                break;
            case Kind::Motd:
                prefixed("", motdText = event.text, ChatMotdInk);
                break;
            case Kind::Status:
                if (event.name.empty()) {
                    running = false;
                    emptyRoom();
                    note(_("The channel is closed."), ChatServerInk);
                } else if (!listed) {
                    token = event.name;
                    note(_("Channel name: ") + display(token), ChatServerInk);
                }
                break;
            default:
                note((event.name.empty() ? wxString() : plain(event.name) + ": ") + display(event.text));
            }
    }

private:
    FixtureRoomHost host;
    std::string topicText, motdText, token;
    std::string base, self, announced;
    unsigned capacity = 0;
    bool running = false, listed = false;

    void showToken(const std::string &peerId)
    {
        const auto now = client.primaryStatus();
        if (!now)
            return;
        char port[5];
        std::snprintf(port, sizeof port, "%04X", static_cast<unsigned>(now->tcp));
        const auto next = base + '_' + peerId.substr(0, 8) + port;
        if (next == token)
            return;
        token = next;
        note(_("Channel name: ") + display(token), ChatServerInk);
    }

    void send(const wxString &text) override
    {
        if (running && host.send(utf8(text)))
            entry->Clear();
        else
            note(running ? _("That line is too long or cannot be sent.") : _("The channel is closed."), ChatServerInk);
    }

    void commandMenu(ActionMenu &menu) override
    {
        menu.action(_("Change Topic..."), [this] { ask(topicText, _("Topic")); }, running);
        menu.action(_("Change Welcome Message..."), [this] { ask(motdText, _("Welcome message")); }, running);
        menu.action(_("Unban User..."), [this] {
            const auto name = promptBox(this, _("User name:"), _("Unban User"));
            if (!name.empty())
                host.moderate(RoomModeration::Unban, utf8(name));
        }, running);
        menu.line();
        menu.action(_("Close Channel"), [this] { leave(); }, running);
        menu.action(_("Copy Channel Name"), [this] { copyToClipboard(display(token)); }, !token.empty());
        menu.line();
        localMenu(menu);
    }

    void ask(std::string &value, const wxString &name)
    {
        wxTextEntryDialog dialog(this, name + ":", name, display(value));
        if (dialog.ShowModal() != wxID_OK)
            return;
        const auto before = std::exchange(value, utf8(dialog.GetValue()));
        if (!host.setRoomText(topicText, motdText)) {
            value = before;
            errorBox(this, listed && &value == &topicText ? _("Use plain letters, digits and symbols, up to 400 characters.") :
                                                            _("Use plain letters, digits and symbols, up to 1,000 characters."));
        }
    }

    void operatorMenu(ActionMenu &menu, const Peer &peer) override
    {
        for (const auto &[text, action] : {std::pair<wxString, RoomModeration>{_("Kick Now"), RoomModeration::Kick}, {_("Ban Now"), RoomModeration::Ban},
             {_("Muzzle Now"), RoomModeration::Mute}, {_("Unmuzzle Now"), RoomModeration::Unmute}})
            menu.action(text, [this, action = action, name = peer.name] { host.moderate(action, name); }, running);
    }
};

// ---- Private messages

class ChatPages::Private : public Conversation {
public:
    Private(wxWindow *parent, ChatPages &pages, const Peer &who)
        : Conversation(parent, pages, who.server ? "opennap-private:" + std::to_string(who.server) : "wpn-private", lower(who.name), false), peer(who)
    {
        setHead(wxString::Format(_("Private message with %s on %s"), plain(peer.name), display(client.networkName(peer.server))));
        note(_("Private messages are not encrypted."));
    }

    bool active() const override { return true; }
    void message(const std::string &text, bool own)
    {
        const auto me = client.assignedName();
        say(own ? (peer.server ? client.servers().at(peer.server).profile.username : me.empty() ? std::string("Me") : me) : peer.name, text, false);
    }
    void notice(const wxString &text) { note(text, ChatServerInk); }
    const Peer peer;

private:
    void send(const wxString &text) override
    {
        if (client.sendPrivate(peer, utf8(text)))
            entry->Clear();
        else
            note(client.serverOnline(peer.server) || (peer.winmx() && client.link() == Client::Link::Online) ? _("This message is too long or cannot be sent.") :
                 _("This network is offline. The message was not sent."), ChatServerInk);
    }
};

// ---- The page

ChatPages::ChatPages(wxWindow *parent, Client &owner, Shell &host) : wxPanel(parent), client(owner), shell(host)
{
    auto *layout = new wxBoxSizer(wxVERTICAL);
    SetSizer(layout);
    tabs = new TabStrip(this);
    layout->Add(tabs, 0, wxEXPAND | wxLEFT | wxTOP, 2);
    stage = new wxPanel(this);
    stage->SetSizer(new wxBoxSizer(wxVERTICAL));
    layout->Add(stage, 1, wxEXPAND);
    channels = new Channels(stage, *this);
    stage->GetSizer()->Add(channels, 1, wxEXPAND);
    tabs->onSelect = [this](const std::string &key) { show(key); };
    tabs->onClose = [this](const std::string &key) { close(key); };
    tabs->onMenu = [this](const std::string &key) {
        if (key == "list")
            return;
        ActionMenu menu;
        menu.action(_("Close"), [this, key] { close(key); });
        PopupMenu(&menu);
    };
    tabs->add("list", _("List Channels"), Glyph::ListChannels);
    client.onListing = [this](const Listing &item) { channels->add(item); };
    client.onPrivate = [this](const Peer &peer, const std::string &text, bool own) {
        openPrivate(peer, false);
        static_cast<Private *>(open.at("p" + peer.key()))->message(text, own);
    };
    client.onPrivateNote = [this](const Peer &peer, const std::string &text) {
        if (const auto found = open.find("p" + peer.key()); found != open.end())
            static_cast<Private *>(found->second)->notice(plain(text));
    };
    client.onRoomEvent = [this](std::int64_t id, const NapEvent &event) {
        if (event.kind == NapEvent::Kind::State) {
            for (auto &[key, page] : open)
                if (auto *room = dynamic_cast<NapRoom *>(page); room && room->home == id)
                    room->event(event);
            return;
        }
        const auto key = "n" + std::to_string(id) + "|" + lower(event.target);
        if (event.kind == NapEvent::Kind::Joined && !open.count(key)) // The server moved us to another channel.
            add(key, display(event.target), Glyph::Room, new NapRoom(stage, *this, id, event.target), true);
        if (const auto found = open.find(key); found != open.end())
            static_cast<NapRoom *>(found->second)->event(event);
    };
}

ChatPages::~ChatPages()
{
    client.onListing = nullptr;
    client.onPrivate = nullptr;
    client.onPrivateNote = nullptr;
    client.onRoomEvent = nullptr;
}

void ChatPages::show(const std::string &key)
{
    channels->Show(key == "list");
    for (auto &[other, page] : open)
        page->Show(other == key);
    tabs->setAttention(key, false);
    stage->Layout();
    if (IsShownOnScreen())
        SetFocus();
}

void ChatPages::SetFocus()
{
    if (const auto found = open.find(tabs->selected()); found != open.end())
        found->second->focus();
    else
        channels->focus();
}

void ChatPages::add(const std::string &key, const wxString &title, Glyph icon, Conversation *page, bool reveal)
{
    page->key = key;
    page->Hide();
    stage->GetSizer()->Add(page, 1, wxEXPAND);
    open[key] = page;
    tabs->add(key, title, icon, reveal);
}

void ChatPages::close(const std::string &key)
{
    const auto found = open.find(key);
    if (found == open.end())
        return;
    auto *page = found->second;
    page->leave();
    open.erase(found);
    page->Hide();
    stage->GetSizer()->Detach(page);
    tabs->remove(key);
    wxTheApp->CallAfter([page] { page->Destroy(); });
}

void ChatPages::closeCurrent() { close(std::string(tabs->selected())); }

void ChatPages::activity(const std::string &key)
{
    const bool seen = IsShownOnScreen() && tabs->selected() == key;
    if (seen)
        return;
    tabs->setAttention(key, true);
    waiting = !IsShownOnScreen() || waiting;
}

void ChatPages::read()
{
    waiting = false;
    tabs->setAttention(tabs->selected(), false);
}

void ChatPages::tick()
{
    std::vector<Conversation *> pages;
    for (auto &[key, page] : open)
        pages.push_back(page);
    for (auto *page : pages)
        page->tick();
    channels->tick();
}

void ChatPages::retheme()
{
    channels->retheme();
    for (auto &[key, page] : open)
        page->retheme();
}

void ChatPages::stopAll()
{
    for (auto &[key, page] : open)
        page->leave();
}

void ChatPages::networkChanged() { channels->networkChanged(); }

void ChatPages::openPrivate(const Peer &peer, bool reveal)
{
    const auto key = "p" + peer.key();
    if (!open.count(key))
        add(key, plain(peer.name), Glyph::Message, new Private(stage, *this, peer), reveal);
    else if (reveal)
        tabs->select(key);
}

void ChatPages::join(const Listing &item)
{
    if (client.settings.desktopLayout("notice-chat") != "1") {
        wxMessageDialog dialog(this, _("Channels are run by the people who host them, not by IronMX. Nobody checks what is said there, and some of it "
                                       "may be offensive or not suitable for children.\n\nThe host and the people in a channel can see your user name "
                                       "and your network address."), _("Chat Channels"), wxOK | wxCANCEL | wxICON_WARNING);
        dialog.SetOKCancelLabels(_("Continue"), _("Cancel"));
        if (dialog.ShowModal() != wxID_OK)
            return;
        client.settings.setDesktopLayout("notice-chat", "1");
    }
    if (open.size() >= 24) {
        shell.status(_("Close a channel before joining another."));
        return;
    }
    if (item.server) {
        const auto key = "n" + std::to_string(item.server) + "|" + lower(item.token);
        if (const auto found = open.find(key); found != open.end()) {
            tabs->select(key);
            if (!found->second->active())
                static_cast<NapRoom *>(found->second)->rejoin();
        } else {
            add(key, display(item.token), Glyph::Room, new NapRoom(stage, *this, item.server, item.token), true);
        }
        return;
    }
    for (const auto &[key, page] : open)
        if (page->shows(item.token)) { // Our own, in the list with the others.
            tabs->select(key);
            return;
        }
    const auto found = client.resolveRoom(item.token);
    if (found.status == RoomResolve::Found)
        joinRoom(*found.room);
    else
        shell.status(resolveText(found.status));
}

void ChatPages::joinRoom(WinMxRoomEndpoint room)
{
    for (auto &[key, page] : open)
        if (auto *old = dynamic_cast<Room *>(page); old && lower(old->endpoint().room) == lower(room.room)) {
            tabs->select(key);
            old->rejoin();
            return;
        }
    auto key = "r" + lower(room.room);
    while (open.count(key)) // That page has moved on to another channel.
        key += '+';
    const auto title = display(roomStem(room.room));
    add(key, title, Glyph::Room, new Room(stage, *this, std::move(room)), true);
}

void ChatPages::joinTyped(const std::string &text)
{
    if (text[0] == '#' || (!roomToken(text) && client.link() != Client::Link::Online)) {
        std::vector<std::int64_t> online;
        for (const auto &[id, server] : client.servers())
            if (server.state == ConnectionState::Connected)
                online.push_back(id);
        if (online.size() == 1) {
            join({online.front(), text, 0, 0, {}, {}});
            return;
        }
        if (online.size() > 1) {
            ActionMenu menu;
            for (const auto id : online)
                menu.action(wxString::Format(_("Join on %s"), display(client.networkName(id))), [this, id, text] { join({id, text, 0, 0, {}, {}}); });
            PopupMenu(&menu);
            return;
        }
    }
    join({0, text, 0, 0, {}, {}});
}

void ChatPages::host()
{
    wxDialog dialog(this, wxID_ANY, _("Host a Channel"));
    auto *layout = new wxBoxSizer(wxVERTICAL);
    const auto self = client.roomSelf();
    bool taken = false; // A primary user can announce one channel.
    for (const auto &[key, page] : open)
        if (const auto *other = dynamic_cast<Hosted *>(page))
            taken = taken || other->onNetwork();
    auto *listed = new wxCheckBox(&dialog, wxID_ANY, _("List it on the WinMX Peer Network"));
    listed->Enable(self && !taken);
    listed->SetValue(self && !taken);
    layout->Add(listed, 0, wxLEFT | wxRIGHT | wxTOP, 10);
    auto *words = label(&dialog, taken ? _("You already have a channel on the network, and there can be only one. This one is for programs on this computer.") :
        self ? _("Everybody on the network can find a listed channel, join it and read along. They connect to your incoming TCP port and see your address. "
                 "A channel that is not listed is for programs on this computer.") :
               _("Only programs on this computer can join this channel. The network lists a channel only during a primary connection."));
    words->Wrap(FromDIP(380));
    layout->Add(words, 0, wxALL, 10);
    auto *grid = new wxFlexGridSizer(2, 6, 8);
    grid->AddGrowableCol(1);
    const auto field = [&](const wxString &text, const wxString &value) {
        grid->Add(label(&dialog, text), 0, wxALIGN_CENTER_VERTICAL);
        auto *control = new wxTextCtrl(&dialog, wxID_ANY, value, wxDefaultPosition, FromDIP(wxSize(260, -1)));
        control->SetName(text);
        grid->Add(control, 1, wxEXPAND);
        return control;
    };
    const auto number = [&](const wxString &text, int value, int low, int high) {
        grid->Add(label(&dialog, text), 0, wxALIGN_CENTER_VERTICAL);
        auto *control = new wxSpinCtrl(&dialog, wxID_ANY, "", wxDefaultPosition, wxDefaultSize, wxSP_ARROW_KEYS, low, high, value);
        control->SetName(text);
        grid->Add(control);
        return control;
    };
    auto *name = field(_("Channel name"), "");
    auto *topic = field(_("Topic"), "");
    auto *motd = field(_("Welcome message"), "");
    auto *limit = number(_("User limit"), 16, 2, 48);
    auto *port = number(_("Port (0 picks one)"), 0, 0, 65535);
    const auto ports = [&] { port->Enable(!listed->GetValue()); }; // A listed channel uses the port of the primary connection.
    listed->Bind(wxEVT_CHECKBOX, [&](wxCommandEvent &) { ports(); });
    ports();
    layout->Add(grid, 0, wxEXPAND | wxLEFT | wxRIGHT, 10);
    auto *logging = new wxCheckBox(&dialog, wxID_ANY, _("Write the conversation to a file"));
    layout->Add(logging, 0, wxALL, 10);
    layout->Add(dialog.CreateButtonSizer(wxOK | wxCANCEL), 0, wxEXPAND | wxALL, 8);
    dialog.SetSizerAndFit(layout);
    dialog.CentreOnParent();
    while (dialog.ShowModal() == wxID_OK) {
        RoomHostConfig config;
        config.room = utf8(name->GetValue());
        config.topic = utf8(topic->GetValue());
        config.motd = utf8(motd->GetValue());
        config.capacity = static_cast<unsigned>(limit->GetValue());
        config.port = static_cast<std::uint16_t>(port->GetValue());
        config.encryption = EncryptionPolicy::AllowUnencrypted;
        if (listed->GetValue()) {
            config.self = client.roomSelf(); // As it is now.
            if (!config.self) {
                errorBox(&dialog, _("The primary connection has ended. Try again when it is back."));
                continue;
            }
        }
        if (logging->GetValue()) {
            wxFileDialog file(&dialog, _("Conversation file"), "", "channel.txt", _("Text files (*.txt)|*.txt"), wxFD_SAVE);
            if (file.ShowModal() != wxID_OK)
                continue;
            config.logFile = std::filesystem::u8path(utf8(file.GetPath()));
        }
        const auto key = "h" + lower(config.room);
        if (open.count(key)) {
            errorBox(&dialog, _("You already host a channel with that name."));
            continue;
        }
        Hosted *page = nullptr;
        try {
            page = new Hosted(stage, *this, config);
        } catch (const std::exception &error) {
            errorBox(&dialog, config.room.empty() ? _("Give the channel a name.") : display(error.what()));
            continue;
        }
        add(key, display(config.room), Glyph::Room, page, true);
        return;
    }
}
