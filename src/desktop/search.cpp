#include "pages.h"

#include <wx/app.h>
#include <wx/dcclient.h>
#include <wx/translation.h>

#include <algorithm>
#include <sstream>

using namespace ironmx;

namespace {

struct Kind { const char *label; unsigned mode; const char *extensions; bool except = false; };
// mode is the type the network itself filters by. The rest is filtered here.
constexpr Kind kinds[] = {
    {"Any File Type", 0, ""},
    {"MP3 Audio - Any Bitrate", 2, "mp3"},
    {"MP3 Audio - 128K or better", 2, "mp3"},
    {"MP3 Audio - 192K or better", 2, "mp3"},
    {"Any Audio", 0, "mp3 ogg wma wav flac ape mpc m4a aac au aiff mid midi opus"},
    {"Any Video", 3, "avi mpg mpeg asf wmv mov mkv mp4 ogm rm rmvb divx vob webm flv"},
    {"Any Picture", 0, "jpg jpeg gif png bmp tif tiff"},
    {"Any Non-MP3 File", 1, "mp3", true},
    {"Archives", 0, "zip rar iso ace 7z tar gz bz2 cab"},
};
constexpr unsigned leastBitrate[] = {0, 0, 128, 192, 0, 0, 0, 0, 0};

struct Slots { int open = -1, all = -1; wxString text; };

// "9003 (3 of 3 available)" from WinMX, "4 in queue" from OpenNap.
Slots readSlots(const std::string &raw)
{
    Slots result;
    auto text = raw;
    if (text.size() > 5 && std::all_of(text.begin(), text.begin() + 4, [](char c) { return c >= '0' && c <= '9'; }) && text[4] == ' ')
        text.erase(0, 5); // The number other clients sort by.
    if (std::sscanf(text.c_str(), "(%d of %d available)", &result.open, &result.all) == 2 && result.open > 0)
        result.text = wxString::Format(_("%d of %d available"), result.open, result.all);
    else {
        const auto at = text.find('(');
        if (at == text.npos || std::sscanf(text.c_str() + at, "(%d of %d available)", &result.open, &result.all) != 2)
            result.open = result.all = -1;
        result.text = display(text);
    }
    return result;
}

struct Words {
    std::string wire;
    std::vector<wxString> without, with;
};

Words readWords(const wxString &text)
{
    Words result;
    std::istringstream input(utf8(text));
    for (std::string word; input >> word;) {
        if (word.size() > 1 && word[0] == '-')
            result.without.push_back(wxString::FromUTF8(word.substr(1)).Lower());
        else if (word.size() > 1 && word[0] == '~')
            result.with.push_back(wxString::FromUTF8(word.substr(1)).Lower());
        else
            result.wire += (result.wire.empty() ? "" : " ") + word;
    }
    return result;
}

} // namespace

constexpr std::size_t maxFound = 5000, maxBrowsed = 100000;

// The result list shared by searches and browsing.
class SearchView::Results : public ClassicList {
public:
    Results(wxWindow *parent, Client &owner, Shell &host, bool browsing, std::function<void()> menuExtra = {})
        : ClassicList(parent, browsing ? _("Files of this user") : _("Search results"),
                      {{_("File"), 330}, {_("Bytes"), 85, true}, {_("Time"), 48, true}, {_("Bitrate"), 50, true}, {_("Freq"), 50, true},
                       {_("User"), 130}, {_("Speed"), 66}, {_("Status / Server"), 180}}),
          client(owner), shell(host), browse(browsing)
    {
        (void)menuExtra;
        setFlat(browsing);
        remember(client.settings, browsing ? "cols3-browse" : "cols3-search");
        onActivate = [this](const std::string &) { download(); };
        onMenu = [this] { menu(); };
    }

    void addHit(const Hit &hit)
    {
        if (total >= (browse ? maxBrowsed : maxFound))
            return;
        const auto group = browse || hit.hash.empty() ? "g" + std::to_string(groups.size()) :
            "g" + hit.hash + ":" + std::to_string(hit.size);
        auto &entry = groups[group];
        if (std::any_of(entry.begin(), entry.end(), [&](const Hit &other) { return other.peer == hit.peer && other.path == hit.path; }))
            return;
        entry.push_back(hit);
        ++total;
        renderGroup(group, entry.size() > 2 ? entry.size() - 1 : 0);
    }

    // Marks what is already being downloaded. Called when transfers change.
    void mark(const std::map<std::pair<std::string, std::uint64_t>, Client::Known> &next)
    {
        if (next == states)
            return;
        // Only the files that changed. The list can be long.
        std::set<std::pair<std::string, std::uint64_t>> changed;
        const auto compare = [&](const auto &from, const auto &with) {
            for (const auto &item : from)
                if (const auto found = with.find(item.first); found == with.end() || found->second != item.second)
                    changed.insert(item.first);
        };
        compare(states, next);
        compare(next, states);
        states = next;
        for (const auto &[key, entry] : groups)
            if (std::any_of(entry.begin(), entry.end(), [&](const Hit &hit) { return changed.count({hit.hash, hit.size}); }))
                renderGroup(key, 0);
    }

    void renderAll()
    {
        for (const auto &item : groups)
            renderGroup(item.first, 0);
    }

    std::vector<Hit> chosen() const
    {
        std::vector<Hit> result;
        for (const auto &key : selection()) {
            const auto parent = parentOf(key);
            const auto &entry = groups.at(parent.empty() ? key : parent);
            if (parent.empty()) { // The whole group. Every user in it has the same file.
                result.insert(result.end(), entry.begin(), entry.end());
            } else if (std::none_of(result.begin(), result.end(), [&](const Hit &other) { return same(other, entry[index(key)]); })) {
                result.push_back(entry[index(key)]);
            }
        }
        return result;
    }

    void download()
    {
        if (client.incomingFolder().empty() && !shell.chooseIncomingFolder())
            return;
        const auto hits = chosen();
        std::set<std::pair<std::string, std::uint64_t>> started;
        unsigned files = 0;
        wxString trouble;
        // Same hash and size is one file with several users.
        for (const auto &hit : hits) {
            std::string problem;
            if (!client.download(hit, problem)) {
                if (!problem.empty() && !started.count({hit.hash, hit.size}))
                    trouble = display(problem);
                continue;
            }
            files += started.insert({hit.hash, hit.size}).second;
        }
        if (files)
            shell.status(wxString::Format(files == 1 ? _("%u file added to Transfers.") : _("%u files added to Transfers."), files));
        else if (!trouble.empty())
            shell.status(trouble);
    }

    bool fullPaths = false;
    std::size_t files() const { return groups.size(); }
    std::size_t users() const { return total; }
    void reset() { groups.clear(); total = 0; clear(); }
    bool openFirst(const std::string &a, const std::string &b, int &result) const
    {
        const auto score = [this](const std::string &key) {
            const auto parent = parentOf(key);
            const auto found = groups.find(parent.empty() ? key : parent);
            if (found == groups.end())
                return 0;
            if (!parent.empty())
                return static_cast<int>(readSlots(found->second[index(key)].status).open > 0);
            return static_cast<int>(std::any_of(found->second.begin(), found->second.end(), [](const Hit &hit) { return readSlots(hit.status).open > 0; }));
        };
        result = score(b) - score(a);
        return result != 0;
    }

private:
    static bool same(const Hit &a, const Hit &b) { return a.peer == b.peer && a.path == b.path; }
    Client &client;
    Shell &shell;
    bool browse;
    std::unordered_map<std::string, std::vector<Hit>> groups;
    std::map<std::pair<std::string, std::uint64_t>, Client::Known> states;
    std::size_t total = 0;

    static std::size_t index(const std::string &key) { return std::strtoull(key.c_str() + key.rfind('/') + 1, nullptr, 10); }

    int inkFor(const Hit &hit) const
    {
        const auto found = states.find({hit.hash, hit.size});
        if (found == states.end())
            return Text;
        switch (found->second) {
        case Client::Known::Incomplete: return MatchesIncomplete;
        case Client::Known::Addable: return client.known(hit) == Client::Known::Running ? NowDownloading : CanBeAdded;
        case Client::Known::Running: return NowDownloading;
        case Client::Known::Complete: return Complete;
        default: return Text;
        }
    }

    std::vector<Cell> cellsFor(const Hit &hit) const
    {
        const auto state = readSlots(hit.status);
        const auto &media = hit.media;
        auto where = state.text;
        if (hit.peer.server)
            where += (where.empty() ? "" : " - ") + display(client.networkName(hit.peer.server));
        return {display(fullPaths || browse ? hit.path : leafName(hit.path)), {grouped(hit.size), -1, static_cast<double>(hit.size)},
                media.seconds ? Cell(duration(media.seconds), -1, media.seconds) : Cell(""),
                media.bitrate ? Cell(wxString::Format("%u", media.bitrate), -1, media.bitrate) : Cell(""),
                media.frequency ? Cell(wxString::Format("%u", media.frequency), -1, media.frequency) : Cell(""),
                display(hit.peer.name), hit.line >= 0 ? Cell(lineName(hit.line), lineInk(hit.line), hit.line) : Cell(""),
                {where, state.open > 0 ? SlotsFree : -1, state.open >= 0 ? static_cast<double>(state.open) : std::numeric_limits<double>::quiet_NaN()}};
    }

    void renderGroup(const std::string &key, std::size_t from)
    {
        const auto &entry = groups.at(key);
        const auto &first = entry.front();
        auto row = cellsFor(first);
        const auto colour = inkFor(first);
        if (entry.size() > 1) {
            unsigned fast = 0, slow = 0, open = 0, busy = 0;
            for (const auto &hit : entry) {
                (hit.line >= 7 ? fast : slow) += 1;
                (readSlots(hit.status).open > 0 ? open : busy) += 1;
            }
            row[5] = {wxString::Format(_("%zu users"), entry.size()), -1, static_cast<double>(entry.size())};
            row[6] = Cell(std::vector<Run>{{wxString::Format("%u", fast), SpeedFast}, {" + ", Text}, {wxString::Format("%u", slow), SpeedSlow}});
            row[6].order = fast;
            row[7] = Cell(std::vector<Run>{{wxString::Format("%u", open), SlotsFree}, {" + ", Text}, {wxString::Format("%u", busy), SpeedSlow},
                                          {_(" available users"), SlotsFree}});
            row[7].order = open;
        }
        set(key, std::move(row), colour);
        if (entry.size() > 1)
            for (auto i = from; i < entry.size(); ++i)
                set(key + "/" + std::to_string(i), cellsFor(entry[i]), inkFor(entry[i]), key);
    }

    void menu()
    {
        const auto keys = selection();
        if (keys.empty())
            return;
        const auto hits = chosen();
        // A group row stands for several users, so it names none of them.
        const bool one = keys.size() == 1 && hits.size() == 1;
        ActionMenu menu;
        menu.strong(_("Download"), [this] { download(); });
        if (!one && keys.size() == 1) {
            auto *from = menu.submenu(_("Download From"));
            for (std::size_t i = 0; i < std::min<std::size_t>(hits.size(), 30); ++i)
                from->action(peerLabel(client, hits[i].peer), [this, hit = hits[i]] {
                    if (client.incomingFolder().empty() && !shell.chooseIncomingFolder()) return;
                    std::string problem;
                    if (!client.download(hit, problem)) shell.status(display(problem));
                });
        }
        menu.line();
        if (one) {
            addUserActions(menu, client, shell, hits.front().peer, {!browse, true, true, true, true, true});
        } else if (keys.size() == 1) {
            auto *people = menu.submenu(_("Users"));
            for (std::size_t i = 0; i < std::min<std::size_t>(hits.size(), 30); ++i)
                addUserActions(*people->submenu(peerLabel(client, hits[i].peer)), client, shell, hits[i].peer);
        }
        menu.line();
        menu.action(_("Search For Alternates..."), [this, hash = hits.front().hash] { shell.searchFor("hash:" + display(hash), true); },
                    keys.size() == 1 && hits.front().peer.winmx() && !hits.front().hash.empty());
        menu.action(_("Copy Information"), [this] { copyToClipboard(copyText()); });
        menu.action(_("Select All"), [this] { selectAll(); });
        PopupMenu(&menu);
    }
};

class SearchView::SearchTab : public wxPanel {
public:
    SearchTab(wxWindow *parent, SearchView &owner) : wxPanel(parent), view(owner), client(owner.client), shell(owner.shell)
    {
        auto *layout = new wxBoxSizer(wxVERTICAL);
        SetSizer(layout);
        auto *controls = new wxBoxSizer(wxHORIZONTAL);

        // Left: the words, and what to look for.
        auto *left = new wxBoxSizer(wxVERTICAL);
        left->Add(label(this, _("Artist and / or Title")), 0, wxLEFT, 24);
        auto *entry = new wxBoxSizer(wxHORIZONTAL);
        entry->Add(new VerticalButton(this, _("CLEAR"), [this] { first->Clear(); second->Clear(); first->SetFocus(); }), 0, wxEXPAND | wxRIGHT, 2);
        auto *fields = new wxBoxSizer(wxVERTICAL);
        const auto field = [&](const wxString &name, const wxString &hint) {
            auto *control = new wxTextCtrl(this, wxID_ANY, "", wxDefaultPosition, FromDIP(wxSize(300, -1)), wxTE_PROCESS_ENTER);
            control->SetName(name);
            control->SetHint(hint);
            control->SetFont(classicFont());
            control->Bind(wxEVT_TEXT_ENTER, [this](wxCommandEvent &) { start(); });
            fields->Add(control, 1, wxEXPAND | wxBOTTOM, 1);
            return control;
        };
        first = field(_("Artist and / or Title"), "");
        second = field(_("More words"), _("More words, -without, ~containing"));
        entry->Add(fields, 1, wxEXPAND);
        left->Add(entry, 1, wxEXPAND);
        auto *types = new wxBoxSizer(wxHORIZONTAL);
        const auto type = [&](const wxString &text, std::vector<unsigned> choices) {
            auto *button = new ClassicButton(this, text, {});
            button->setAction([this, button, choices] {
                if (choices.size() == 1) { setKind(choices.front()); return; }
                ActionMenu menu;
                for (const auto item : choices)
                    menu.choice(wxGetTranslation(wxString::FromUTF8(kinds[item].label)), kind == item, [this, item] { setKind(item); });
                button->popup(menu);
            });
            types->Add(button, 0, wxRIGHT, 1);
        };
        type(_("Audio"), {1, 2, 3, 4});
        type(_("Video"), {5});
        type(_("Pictures"), {6});
        kindButton = new ClassicButton(this, "", [this] {
            ActionMenu menu;
            for (unsigned i = 0; i < std::size(kinds); ++i)
                menu.choice(wxGetTranslation(wxString::FromUTF8(kinds[i].label)), kind == i, [this, i] { setKind(i); });
            kindButton->popup(menu);
        });
        types->Add(kindButton, 1);
        left->Add(types, 0, wxEXPAND | wxTOP, 1);
        auto *limits = new wxBoxSizer(wxHORIZONTAL);
        networkButton = new ClassicButton(this, _("All Available Networks"), [this] {
            ActionMenu menu;
            const auto add = [&](const wxString &text, std::int64_t id) {
                menu.choice(text, network == id, [this, text, id] { network = id; networkButton->SetLabel(text); });
            };
            add(_("All Available Networks"), -1);
            add(_("WinMX Peer Network"), 0);
            for (const auto &[id, server] : client.servers())
                if (server.state == ConnectionState::Connected)
                    add(display(client.networkName(id)), id);
            networkButton->popup(menu);
        });
        limits->Add(networkButton, 1, wxRIGHT, 1);
        lineButton = new ClassicButton(this, _("Any Connection"), [this] {
            ActionMenu menu;
            const auto add = [&](const wxString &text, int value) {
                menu.choice(text, line == value, [this, text, value] { line = value; lineButton->SetLabel(text); });
            };
            add(_("Any Connection"), 0);
            menu.line();
            for (int value = 10; value > 0; --value)
                add(value == 10 ? _("T3 or faster") : lineName(value) + _(" or faster"), value);
            lineButton->popup(menu);
        });
        limits->Add(lineButton, 1);
        left->Add(limits, 0, wxEXPAND | wxTOP, 1);
        controls->Add(left, 0, wxEXPAND | wxRIGHT, 2);

        // Middle: start, stop, close.
        auto *middle = new wxBoxSizer(wxVERTICAL);
        const auto place = [this](wxSizer *box, const wxString &text, std::function<void()> run, int proportion = 0, int width = 23) {
            auto *button = new ClassicButton(this, text, std::move(run));
            button->setWidth(width);
            box->Add(button, proportion, wxEXPAND | wxBOTTOM, 1);
            return button;
        };
        searchButton = place(middle, _("Search"), [this] { start(); }, 1);
        place(middle, _("Search In New Window"), [this] { view.openSearch(first->GetValue() + " " + second->GetValue(), true); });
        auto *pair = new wxBoxSizer(wxHORIZONTAL);
        stopButton = new ClassicButton(this, _("Stop"), [this] { stop(); });
        pair->Add(stopButton, 1, wxRIGHT, 1);
        pair->Add(new ClassicButton(this, _("Close"), [this] { view.close(key); }), 1);
        middle->Add(pair, 0, wxEXPAND);
        controls->Add(middle, 0, wxEXPAND | wxRIGHT, 2);

        // Right: what to do with results.
        auto *right = new wxFlexGridSizer(2, 1, 1);
        right->AddGrowableCol(0);
        right->AddGrowableCol(1);
        for (int i = 0; i < 3; ++i)
            right->AddGrowableRow(i);
        const auto option = [&](const wxString &text, std::function<void()> run) {
            auto *button = new ClassicButton(this, text, std::move(run));
            button->setWidth(23);
            right->Add(button, 1, wxEXPAND);
            return button;
        };
        downloadButton = option(_("Download"), [this] { results->download(); });
        option(_("Manually Resume..."), [this] { resume(); })->SetToolTip(_("Add the selected user to an incomplete download with the same file"));
        findButton = option("", [this] {
            ActionMenu menu;
            minuteChoices(menu, client.settings.transferPreferences().findMinutes, [this](unsigned value) { automatic(value, -1); });
            findButton->popup(menu);
        });
        queueButton = option("", [this] {
            ActionMenu menu;
            queueChoices(menu, client.settings.transferPreferences().enterQueue, [this](unsigned value) { automatic(-1, static_cast<int>(value)); });
            queueButton->popup(menu);
        });
        availableButton = option(_("Available Files On Top"), [this] {
            availableButton->setActive(!availableButton->active());
            client.settings.setDesktopLayout("search-available", availableButton->active() ? "1" : "0");
            order();
        });
        pathsButton = option(_("Show Full Paths"), [this] {
            pathsButton->setActive(!pathsButton->active());
            client.settings.setDesktopLayout("search-paths", pathsButton->active() ? "1" : "0");
            results->fullPaths = pathsButton->active();
            results->renderAll();
        });
        controls->Add(right, 0, wxEXPAND);
        layout->Add(controls, 0, wxLEFT | wxRIGHT | wxTOP, 3);

        legend = new wxPanel(this);
        legend->SetBackgroundStyle(wxBG_STYLE_PAINT);
        legend->SetMinSize(FromDIP(wxSize(-1, 19)));
        legend->Bind(wxEVT_PAINT, [this](wxPaintEvent &) {
            wxPaintDC dc(legend);
            dc.SetBackground(wxBrush(ink(Chrome)));
            dc.Clear();
            dc.SetFont(classicFont());
            dc.SetTextForeground(ink(ChromeInk));
            int x = FromDIP(4);
            for (const auto role : {MatchesIncomplete, CanBeAdded, NowDownloading}) {
                dc.SetPen(*wxBLACK_PEN);
                dc.SetBrush(wxBrush(ink(role)));
                dc.DrawRectangle(x, FromDIP(4), FromDIP(28), FromDIP(11));
                x += FromDIP(34);
                const auto text = role == CanBeAdded ? _("Can be added to running multi-point download") : inkLabel(role);
                dc.DrawText(text, x, (legend->GetClientSize().y - dc.GetCharHeight()) / 2);
                x += dc.GetTextExtent(text).x + FromDIP(24);
            }
        });
        layout->Add(legend, 0, wxEXPAND);
        results = new Results(this, client, shell, false);
        results->onSelect = [this] { downloadButton->Enable(!results->selection().empty()); };
        layout->Add(results, 1, wxEXPAND | wxLEFT | wxRIGHT, 2);
        note = label(this, _("Type a few words and press Enter."));
        layout->Add(note, 0, wxEXPAND | wxALL, 3);

        availableButton->setActive(client.settings.desktopLayout("search-available") != "0");
        pathsButton->setActive(client.settings.desktopLayout("search-paths") == "1");
        results->fullPaths = pathsButton->active();
        long saved = 0;
        display(client.settings.desktopLayout("search-kind")).ToLong(&saved);
        setKind(saved >= 0 && saved < static_cast<long>(std::size(kinds)) ? static_cast<unsigned>(saved) : 0);
        downloadButton->Disable();
        stopButton->Disable();
        order();
        refreshOptions();
    }

    ~SearchTab() override { client.stopSearch(id); }

    void setWords(const wxString &words) { first->SetValue(words); }
    void focus() { first->SetFocus(); }

    void start()
    {
        const auto typed = (first->GetValue() + " " + second->GetValue()).Trim(true).Trim(false);
        if (typed.empty()) {
            first->SetFocus();
            return;
        }
        words = readWords(typed);
        if (words.wire.empty()) {
            note->SetLabel(_("Give at least one word to look for, not only words to leave out."));
            return;
        }
        client.stopSearch(id);
        results->reset();
        const auto next = client.search(words.wire, kinds[kind].mode, network);
        id = next;
        used = kind;
        slowest = line;
        view.tabs->setTitle(key, typed);
        stopButton->Enable(id != 0);
        note->SetLabel(id ? _("Searching...") : client.anyOnline() ? _("The network did not accept these search words.")
                                                                 : _("Connect to a network before searching."));
        client.settings.setDesktopLayout("search-kind", std::to_string(kind));
    }

    void stop()
    {
        client.stopSearch(std::exchange(id, 0));
        stopButton->Disable();
        count(true);
    }

    bool accept(std::uint32_t search, const Hit &hit)
    {
        if (!id || search != id)
            return false;
        const auto name = display(hit.path).Lower();
        const auto &type = kinds[used];
        const std::string extensions = type.extensions;
        if (!extensions.empty()) {
            const auto dot = hit.path.rfind('.');
            const auto extension = dot == hit.path.npos ? std::string{} : utf8(display(hit.path.substr(dot + 1)).Lower());
            const bool listed = !extension.empty() && (" " + extensions + " ").find(" " + extension + " ") != std::string::npos;
            if (listed == type.except)
                return true;
        }
        if ((leastBitrate[used] && hit.media.bitrate < leastBitrate[used]) || (slowest && hit.line < slowest))
            return true;
        for (const auto &word : words.without)
            if (name.Contains(word))
                return true;
        for (const auto &word : words.with)
            if (!name.Contains(word))
                return true;
        results->addHit(hit);
        dirty = true;
        return true;
    }

    void tick(const std::map<std::pair<std::string, std::uint64_t>, Client::Known> &known)
    {
        results->mark(known);
        if (std::exchange(dirty, false))
            count(false);
    }

    void refreshOptions()
    {
        const auto preferences = client.settings.transferPreferences();
        findButton->SetLabel(findLabel(preferences.findMinutes));
        queueButton->SetLabel(queueLabel(preferences.enterQueue));
    }

    std::string key;
    wxPanel *legend;
    Results *results;

private:
    SearchView &view;
    Client &client;
    Shell &shell;
    wxTextCtrl *first, *second;
    ClassicButton *kindButton, *networkButton, *lineButton, *searchButton, *stopButton, *downloadButton, *findButton, *queueButton,
        *availableButton, *pathsButton;
    wxStaticText *note;
    unsigned kind = 0, used = 0;
    int line = 0, slowest = 0;
    std::int64_t network = -1;
    std::uint32_t id = 0;
    Words words;
    bool dirty = false;

    void setKind(unsigned next)
    {
        kind = next;
        kindButton->SetLabel(wxGetTranslation(wxString::FromUTF8(kinds[kind].label)));
    }

    void order()
    {
        if (availableButton->active())
            results->priority = [this](const std::string &a, const std::string &b) { int value = 0; results->openFirst(a, b, value); return value; };
        else
            results->priority = nullptr;
        results->resort();
    }

    void count(bool stopped)
    {
        note->SetLabel(wxString::Format(_("%zu files from %zu results"), results->files(), results->users()) + (stopped ? _(". Stopped.") : wxString(".")));
    }

    void automatic(int minutes, int queue)
    {
        auto preferences = client.settings.transferPreferences();
        if (minutes >= 0) preferences.findMinutes = static_cast<unsigned>(minutes);
        if (queue >= 0) preferences.enterQueue = static_cast<unsigned>(queue);
        client.settings.setTransferPreferences(preferences);
        client.reload();
        refreshOptions();
    }

    void resume()
    {
        const auto hits = results->chosen();
        if (hits.empty()) {
            shell.status(_("Select a file in the results first."));
            return;
        }
        ActionMenu menu;
        for (const auto &item : client.downloads())
            if (!item.server && item.row.size == hits.front().size && item.row.legacyHash == hits.front().hash && item.row.phase != TransferPhase::Complete)
                menu.action(wxString::FromUTF8(std::filesystem::u8path(item.row.destination).filename().u8string()), [this, hits, group = item.row.id] {
                    unsigned added = 0;
                    for (const auto &hit : hits)
                        added += client.addSource(group, hit);
                    client.retry(group);
                    shell.status(added ? _("Added to the download.") : _("These users already belong to that download."));
                });
        if (!menu.GetMenuItemCount())
            menu.action(_("No incomplete download has this exact file"), [] {}, false);
        PopupMenu(&menu);
    }
};

class SearchView::BrowseTab : public wxPanel {
public:
    BrowseTab(wxWindow *parent, SearchView &owner, const Peer &who) : wxPanel(parent), peer(who), view(owner), client(owner.client)
    {
        auto *layout = new wxBoxSizer(wxVERTICAL);
        SetSizer(layout);
        auto *bar = new wxBoxSizer(wxHORIZONTAL);
        bar->Add(label(this, _("Filter")), 0, wxALIGN_CENTER_VERTICAL | wxLEFT | wxRIGHT, 4);
        filter = new wxTextCtrl(this, wxID_ANY);
        filter->SetName(_("Filter"));
        filter->Bind(wxEVT_TEXT, [this](wxCommandEvent &) {
            if (hits.size() > 5000)
                typing.StartOnce(300); // A long list waits for the end of the word.
            else
                render();
        });
        typing.Bind(wxEVT_TIMER, [this](wxTimerEvent &) { render(); });
        bar->Add(filter, 1, wxALIGN_CENTER_VERTICAL | wxRIGHT, 2);
        const auto button = [&](const wxString &text, std::function<void()> run) {
            auto *item = new ClassicButton(this, text, std::move(run));
            bar->Add(item, 0, wxRIGHT, 2);
            return item;
        };
        button(_("Download"), [this] { results->download(); });
        button(_("Refresh"), [this] { start(); });
        stopButton = button(_("Stop"), [this] { client.stopBrowse(peer); finish(_("Stopped.")); });
        button(_("Close"), [this] { view.close("b" + peer.key()); });
        layout->Add(bar, 0, wxEXPAND | wxALL, 2);
        results = new Results(this, client, owner.shell, true);
        layout->Add(results, 1, wxEXPAND | wxLEFT | wxRIGHT, 2);
        note = label(this, "");
        layout->Add(note, 0, wxEXPAND | wxALL, 3);
        start();
    }
    ~BrowseTab() override { client.stopBrowse(peer); }

    void start()
    {
        hits.clear();
        results->reset();
        ended = !client.browse(peer);
        stopButton->Enable(!ended);
        note->SetLabel(ended ? _("This network is offline.") : wxString::Format(_("Asking %s for a file list..."), display(peer.name)));
    }

    void add(const Hit &hit)
    {
        if (hits.size() >= maxBrowsed)
            return;
        hits.push_back(hit);
        if (matches(hit))
            results->addHit(hit);
        dirty = true;
    }

    void finish(const wxString &text)
    {
        ended = true;
        stopButton->Disable();
        note->SetLabel(wxString::Format(_("%zu files from %s. "), hits.size(), display(peer.name)) + text);
    }

    void tick(const std::map<std::pair<std::string, std::uint64_t>, Client::Known> &known)
    {
        results->mark(known);
        if (std::exchange(dirty, false) && !ended)
            note->SetLabel(wxString::Format(_("%zu files received..."), hits.size()));
    }

    const Peer peer;

private:
    SearchView &view;
    Client &client;
    wxTextCtrl *filter;
    ClassicButton *stopButton;
    Results *results;
    wxStaticText *note;
    std::vector<Hit> hits;
    wxTimer typing;
    bool ended = false, dirty = false;

    bool matches(const Hit &hit) const
    {
        const auto wanted = filter->GetValue().Lower();
        return wanted.empty() || display(hit.path).Lower().Contains(wanted);
    }

    void render()
    {
        results->reset();
        for (const auto &hit : hits)
            if (matches(hit))
                results->addHit(hit);
    }
};

SearchView::SearchView(wxWindow *parent, Client &owner, Shell &host) : wxPanel(parent), client(owner), shell(host)
{
    auto *layout = new wxBoxSizer(wxVERTICAL);
    SetSizer(layout);
    auto *bar = new wxBoxSizer(wxHORIZONTAL);
    bar->Add(new ClassicButton(this, _("Open New Search"), [this] { openSearch("", false); }, Glyph::NewSearch), 0, wxRIGHT, 2);
    tabs = new TabStrip(this);
    bar->Add(tabs, 1, wxEXPAND);
    layout->Add(bar, 0, wxEXPAND | wxLEFT | wxTOP, 2);
    stage = new wxPanel(this);
    stage->SetSizer(new wxBoxSizer(wxVERTICAL));
    layout->Add(stage, 1, wxEXPAND);
    tabs->onSelect = [this](const std::string &key) { show(key); };
    tabs->onClose = [this](const std::string &key) { close(key); };
    tabs->onMenu = [this](const std::string &key) {
        ActionMenu menu;
        menu.action(_("Close"), [this, key] { close(key); });
        menu.action(_("Close Others"), [this, key] { for (const auto &other : tabs->keys()) if (other != key) close(other); });
        PopupMenu(&menu);
    };
    client.onHit = [this](std::uint32_t id, const Hit &hit) {
        for (auto &[key, page] : pages)
            if (auto *search = dynamic_cast<SearchTab *>(page); search && search->accept(id, hit))
                return;
    };
    client.onBrowseHit = [this](const Hit &hit) {
        if (const auto found = pages.find("b" + hit.peer.key()); found != pages.end())
            static_cast<BrowseTab *>(found->second)->add(hit);
    };
    client.onBrowseEnd = [this](const Peer &peer, const std::string &text) {
        if (const auto found = pages.find("b" + peer.key()); found != pages.end())
            static_cast<BrowseTab *>(found->second)->finish(display(text));
    };
    openSearch("", false);
}

void SearchView::openSearch(const wxString &words, bool start)
{
    if (pages.size() >= 24) {
        shell.status(_("Close a search before opening another."));
        return;
    }
    auto *page = new SearchTab(stage, *this);
    page->key = "s" + std::to_string(++serial);
    page->setWords(words);
    page->Hide();
    stage->GetSizer()->Add(page, 1, wxEXPAND);
    pages[page->key] = page;
    tabs->add(page->key, words.empty() ? _("New Search") : words, Glyph::Search);
    if (start)
        page->start();
    page->focus();
}

void SearchView::SetFocus()
{
    const auto found = pages.find(tabs->selected());
    if (found == pages.end())
        return;
    if (auto *search = dynamic_cast<SearchTab *>(found->second))
        search->focus();
    else
        found->second->SetFocus();
}

void SearchView::openBrowse(const Peer &peer)
{
    const auto key = "b" + peer.key();
    if (pages.count(key)) {
        tabs->select(key);
        return;
    }
    if (pages.size() >= 24) {
        shell.status(_("Close a search before opening another."));
        return;
    }
    auto *page = new BrowseTab(stage, *this, peer);
    page->Hide();
    stage->GetSizer()->Add(page, 1, wxEXPAND);
    pages[key] = page;
    tabs->add(key, display(peer.name), Glyph::Browse);
}

void SearchView::show(const std::string &key)
{
    for (auto &[other, page] : pages)
        page->Show(other == key);
    stage->Layout();
    if (IsShownOnScreen())
        SetFocus(); // Hiding the page that had the focus would leave the keyboard dead.
}

void SearchView::close(const std::string &key)
{
    const auto found = pages.find(key);
    if (found == pages.end())
        return;
    auto *page = found->second;
    pages.erase(found);
    page->Hide();
    stage->GetSizer()->Detach(page);
    tabs->remove(key);
    page->CallAfter([page] { page->Destroy(); });
    if (pages.empty())
        openSearch("", false);
}

void SearchView::closeCurrent() { close(std::string(tabs->selected())); }

void SearchView::tick()
{
    // What the results need to know about running and incomplete downloads.
    std::map<std::pair<std::string, std::uint64_t>, Client::Known> known;
    for (const auto &item : client.downloads())
        known[{item.row.legacyHash, item.row.size}] = item.row.phase == TransferPhase::Complete ? Client::Known::Complete :
            item.row.phase == TransferPhase::Receiving ? Client::Known::Addable : Client::Known::Incomplete;
    for (auto &[key, page] : pages) {
        if (auto *search = dynamic_cast<SearchTab *>(page))
            search->tick(known);
        else
            static_cast<BrowseTab *>(page)->tick(known);
    }
}

void SearchView::retheme()
{
    for (auto &[key, page] : pages) {
        if (auto *search = dynamic_cast<SearchTab *>(page)) {
            search->legend->Refresh();
            search->refreshOptions();
        }
        page->Refresh();
    }
}
