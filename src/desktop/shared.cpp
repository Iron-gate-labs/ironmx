#include "pages.h"

#include <wx/utils.h>
#include <wx/checkbox.h>
#include <wx/dirdlg.h>
#include <wx/msgdlg.h>
#include <wx/progdlg.h>
#include <wx/translation.h>

#include <algorithm>
#include <atomic>
#include <future>
#include <sstream>

using namespace ironmx;
namespace fs = std::filesystem;

namespace {

struct FileType { const char *label; const char *extensions; };
constexpr FileType fileTypes[] = {
    {"MP3 Audio (.mp3)", "mp3"},
    {"OGG Audio (.ogg)", "ogg"},
    {"Video (.avi .asf .mpg .mpeg .mkv .mp4)", "avi asf mpg mpeg mkv mp4"},
    {"Pictures (.jpg .jpeg .gif .png)", "jpg jpeg gif png"},
    {"Server Address Files (.wsx)", "wsx"},
    {"Other Audio Types (.wav .au .aiff .midi .mpc .flac .wma)", "wav au aiff midi mpc flac wma"},
    {"Archive (.zip .iso .rar .7z)", "zip iso rar 7z"},
};

std::set<std::string> words(const std::string &text)
{
    std::istringstream input(text);
    std::set<std::string> result;
    for (std::string word; input >> word;) {
        while (!word.empty() && (word.front() == '.' || word.front() == '*'))
            word.erase(0, 1);
        for (auto &c : word)
            if (c >= 'A' && c <= 'Z')
                c += 'a' - 'A';
        if (!word.empty() && word.find_first_of("/\\\"") == word.npos)
            result.insert(word);
    }
    return result;
}

std::string join(const std::set<std::string> &items)
{
    std::string text;
    for (const auto &item : items)
        text += (text.empty() ? "" : " ") + item;
    return text;
}

// A folder can hold more files than anybody reads, so its rows are made when it is opened.
constexpr std::size_t rowsAtOnce = 2000;
bool isMore(const std::string &key) { return key.size() > 2 && key.compare(key.size() - 2, 2, "//") == 0; }

} // namespace

bool chooseFileTypes(wxWindow *parent, std::string &extensions)
{
    wxDialog dialog(parent, wxID_ANY, _("Shared File Types"));
    auto *layout = new wxBoxSizer(wxVERTICAL);
    auto chosen = words(extensions);
    const bool all = chosen.empty();
    auto *everything = new wxCheckBox(&dialog, wxID_ANY, _("All files"));
    everything->SetValue(all);
    layout->Add(everything, 0, wxLEFT | wxRIGHT | wxTOP, 10);
    std::vector<wxCheckBox *> boxes;
    for (const auto &type : fileTypes) {
        auto *box = new wxCheckBox(&dialog, wxID_ANY, wxGetTranslation(wxString::FromUTF8(type.label)));
        const auto list = words(type.extensions);
        box->SetValue(!all && std::all_of(list.begin(), list.end(), [&](const auto &item) { return chosen.count(item); }));
        if (box->GetValue())
            for (const auto &item : list)
                chosen.erase(item);
        layout->Add(box, 0, wxLEFT | wxRIGHT | wxTOP, 10);
        boxes.push_back(box);
    }
    layout->Add(label(&dialog, _("Other file extensions")), 0, wxLEFT | wxTOP, 28);
    auto *other = new wxTextCtrl(&dialog, wxID_ANY, all ? wxString() : display(join(chosen)), wxDefaultPosition, parent->FromDIP(wxSize(250, -1)));
    other->SetName(_("Other file extensions"));
    layout->Add(other, 0, wxLEFT | wxRIGHT | wxEXPAND, 28);
    layout->Add(label(&dialog, _("(separate with spaces)")), 0, wxLEFT | wxBOTTOM, 28);
    layout->Add(dialog.CreateButtonSizer(wxOK | wxCANCEL), 0, wxEXPAND | wxALL, 8);
    const auto enable = [&] {
        for (auto *box : boxes) box->Enable(!everything->GetValue());
        other->Enable(!everything->GetValue());
    };
    everything->Bind(wxEVT_CHECKBOX, [&](wxCommandEvent &) { enable(); });
    enable();
    dialog.SetSizerAndFit(layout);
    dialog.CentreOnParent();
    while (dialog.ShowModal() == wxID_OK) {
        std::set<std::string> result;
        if (!everything->GetValue()) {
            result = words(utf8(other->GetValue()));
            for (std::size_t i = 0; i < boxes.size(); ++i)
                if (boxes[i]->GetValue())
                    result.merge(words(fileTypes[i].extensions));
            if (result.empty()) {
                errorBox(&dialog, _("Choose at least one type, or All files."));
                continue;
            }
        }
        extensions = join(result);
        return true;
    }
    return false;
}

SharedView::SharedView(wxWindow *parent, Client &owner, Shell &host) : wxPanel(parent), client(owner), shell(host)
{
    auto *layout = new wxBoxSizer(wxVERTICAL);
    SetSizer(layout);
    auto *bar = new wxBoxSizer(wxHORIZONTAL);
    const auto button = [&](const wxString &text, Glyph icon, std::function<void()> run) {
        auto *item = new ClassicButton(this, text, std::move(run), icon);
        bar->Add(item, 1, wxRIGHT, 2);
        return item;
    };
    button(_("Share Folder"), Glyph::Add, [this] { addFolder(false); });
    unshare = button(_("Unshare Folder"), Glyph::Remove, [this] { removeFolder(); });
    button(_("Refresh"), Glyph::Refresh, [this] { client.refreshShares(); });
    button(_("Shared File Types"), Glyph::Types, [this] { types(); });
    button(_("Scan For Media"), Glyph::Media, [this] { addFolder(true); });
    layout->Add(bar, 0, wxEXPAND | wxALL, 2);
    files = new ClassicList(this, _("Shared files"), {{_("File Path"), 420}, {_("Size"), 90, true}, {_("Bitrate"), 60, true}, {_("Freq"), 60, true}, {_("Time"), 60, true}});
    files->remember(client.settings, "cols3-shared");
    layout->Add(files, 1, wxEXPAND | wxLEFT | wxRIGHT, 2);
    auto *foot = new wxBoxSizer(wxHORIZONTAL);
    auto *words = new wxBoxSizer(wxVERTICAL);
    summary = label(this, "");
    announced = label(this, "");
    words->Add(summary, 0, wxEXPAND);
    words->Add(announced, 0, wxEXPAND);
    foot->Add(words, 1, wxALIGN_CENTER_VERTICAL | wxLEFT, 6);
    share = new ClassicButton(this, _("Start Sharing"), [this] { client.setSharing(!client.sharing()); refresh(); });
    share->setWidth(16);
    foot->Add(share, 0, wxALL, 2);
    layout->Add(foot, 0, wxEXPAND);
    files->onActivate = [this](const std::string &key) {
        if (const auto folder = files->parentOf(key); isMore(key))
            fill(folder, loaded[folder] + rowsAtOnce);
        else
            files->toggle(key);
    };
    files->onExpand = [this](const std::string &key, bool open) {
        if (open)
            return fill(key, rowsAtOnce);
        loaded.erase(key);
        files->removeChildren(key);
    };
    files->onSorted = [this] { for (const auto &[folder, rows] : std::map(loaded)) fill(folder, rows); };
    files->priority = [](const std::string &a, const std::string &b) { return isMore(a) - isMore(b); };
    files->onSelect = [this] { unshare->Enable(!selectedFolder().empty()); };
    files->onMenu = [this] { menu(); };
    refresh();
}

std::string SharedView::selectedFolder() const
{
    // The shared folder that holds the selected row, not one of its subfolders.
    const auto keys = files->selection();
    if (keys.empty())
        return {};
    auto path = keys.front();
    if (const auto parent = files->parentOf(path); !parent.empty())
        path = parent;
    const auto folders = client.settings.sharedFolders();
    std::string best;
    for (const auto &folder : folders) {
        const auto text = folder.u8string();
        if ((path == text || path.rfind(text + "/", 0) == 0) && text.size() > best.size())
            best = text;
    }
    return best;
}

void SharedView::refresh()
{
    if (const auto *library = client.shares(); library && (shown != client.sharesVersion() + 1 || lit != client.sharing())) {
        shown = client.sharesVersion() + 1;
        lit = client.sharing();
        std::unordered_set<std::string> keep;
        auto folders = library->folders();
        std::set<std::string> known;
        for (const auto &folder : folders)
            known.insert(folder.path);
        for (const auto &folder : client.settings.sharedFolders())
            if (!known.count(folder.u8string()))
                folders.push_back({folder.u8string(), 0, 0});
        for (const auto &folder : folders) {
            keep.insert(folder.path);
            Cell name(wxString::FromUTF8(folder.path) + "/");
            name.icon = lit ? Glyph::FolderShared : Glyph::Folder;
            files->set(folder.path, {name, folder.files ? Cell(grouped(folder.bytes), -1, static_cast<double>(folder.bytes)) : Cell("")}, Text);
            files->setMore(folder.path, folder.files);
        }
        for (const auto &[folder, rows] : std::map(loaded)) {
            if (!keep.count(folder)) {
                loaded.erase(folder);
                continue;
            }
            for (const auto &key : files->childrenOf(folder))
                keep.insert(key);
        }
        files->retain(keep);
        for (const auto &[folder, rows] : std::map(loaded))
            fill(folder, rows);
    }
    const auto put = [](wxStaticText *control, const std::string &text) {
        if (const auto value = display(text); control->GetLabelText() != value) {
            control->SetLabelText(value);
            control->SetToolTip(value); // It may be longer than the window.
        }
    };
    put(summary, client.sharingText());
    put(announced, client.announcedText());
    share->SetLabel(client.sharing() ? _("Stop Sharing") : _("Start Sharing"));
    share->Enable(client.sharing() || !client.settings.sharedFolders().empty());
    unshare->Enable(!selectedFolder().empty());
}

void SharedView::fill(const std::string &folder, std::size_t rows)
{
    const auto *library = client.shares();
    if (!library)
        return;
    const auto column = std::clamp(files->sortColumn(), 0, 4);
    const auto list = library->page(folder, static_cast<ShareIndex::Order>(column), files->sortColumn() < 0 || files->sortAscending(), 0, rows + 1);
    std::unordered_set<std::string> keep;
    for (std::size_t i = 0; i < std::min(rows, list.size()); ++i) {
        const auto &file = list[i];
        const auto key = file.path.u8string();
        keep.insert(key);
        const auto &media = file.media;
        files->set(key, {wxString::FromUTF8(file.path.filename().u8string()), {grouped(file.size), -1, static_cast<double>(file.size)},
                         media.bitrate ? Cell(wxString::Format("%u", media.bitrate), -1, media.bitrate) : Cell(""),
                         media.frequency ? Cell(wxString::Format("%u", media.frequency), -1, media.frequency) : Cell(""),
                         media.seconds ? Cell(duration(media.seconds), -1, media.seconds) : Cell("")},
                   file.size > wpnSizeLimit ? Stopped : Text, folder);
    }
    loaded[folder] = rows;
    if (list.size() > rows) {
        keep.insert(folder + "//");
        files->set(folder + "//", {_("Show more files...")}, Stopped, folder);
    }
    std::vector<std::string> gone;
    for (const auto &key : files->childrenOf(folder))
        if (!keep.count(key))
            gone.push_back(key);
    if (gone.size() > 100) { // One by one takes long.
        files->removeChildren(folder);
        return fill(folder, rows);
    }
    for (const auto &key : gone)
        files->remove(key);
}

void SharedView::addFolder(bool media)
{
    wxDirDialog dialog(this, media ? _("Choose a folder to scan for media") : _("Choose a folder to share"), wxGetHomeDir(), wxDD_DIR_MUST_EXIST);
    if (dialog.ShowModal() != wxID_OK)
        return;
    try {
        const auto path = fs::canonical(fs::u8path(utf8(dialog.GetPath())));
        SharedFolderRule rule{path, {}, true};
        if (path == path.root_path())
            throw std::invalid_argument("Choose a folder inside the file system, not all of it.");
        if (std::error_code none; fs::equivalent(path, fs::u8path(utf8(wxGetHomeDir())), none) &&
            !askBox(this, _("This is your whole home folder. It can hold private files. Share all of it?"), _("Share Folder")))
            return;
        if (media) {
            rule.extensions = "mp3 flac ogg opus wav aac m4a wma mp4 mkv avi webm mov mpg mpeg";
            std::atomic<std::size_t> found{0};
            std::atomic<bool> stop{false};
            auto count = std::async(std::launch::async, [&] {
                return walkSharedFolders({rule}, [&](FoundFolder &folder) { found += folder.files.size(); return !stop; });
            });
            if (count.wait_for(std::chrono::milliseconds(300)) != std::future_status::ready) {
                wxProgressDialog busy(_("Scan For Media"), _("Looking for media files..."), 100, this, wxPD_APP_MODAL | wxPD_CAN_ABORT);
                while (count.wait_for(std::chrono::milliseconds(50)) != std::future_status::ready)
                    if (!busy.Pulse(wxString::Format(_("%s media files so far"), grouped(found))))
                        stop = true;
            }
            if (!count.get())
                return;
            if (!found) {
                errorBox(this, _("No media files were found in that folder."), _("Scan For Media"));
                return;
            }
            if (!askBox(this, wxString::Format(_("%s media files were found. Share them from this folder?"), grouped(found)), _("Scan For Media")))
                return;
        }
        const bool first = client.settings.sharedFolders().empty();
        client.settings.setSharedFolder(path, true);
        client.settings.setSharedFolderRule(rule);
        if (!client.sharing() && (first || askBox(this, _("Sharing is off. Start sharing every folder in this list now?"), _("Share Folder"))))
            client.setSharing(true);
        client.refreshShares();
    } catch (const std::exception &error) {
        errorBox(this, display(error.what()));
    }
}

void SharedView::removeFolder()
{
    const auto folder = selectedFolder();
    if (folder.empty())
        return;
    try {
        client.settings.setSharedFolder(fs::u8path(folder), false);
        client.refreshShares();
    } catch (const std::exception &error) {
        errorBox(this, display(error.what()));
    }
}

void SharedView::types()
{
    auto rules = client.settings.sharedFolderRules();
    if (rules.empty()) {
        errorBox(this, _("Share a folder first. Then choose which file types in it are shared."), _("Shared File Types"));
        return;
    }
    auto extensions = rules.front().extensions;
    if (!chooseFileTypes(this, extensions))
        return;
    try {
        client.settings.atomically([&] {
            for (auto &rule : rules) {
                rule.extensions = extensions;
                client.settings.setSharedFolderRule(rule);
            }
        });
        client.refreshShares();
    } catch (const std::exception &error) {
        errorBox(this, display(error.what()));
    }
}

void SharedView::menu()
{
    const auto keys = files->selection();
    if (keys.empty())
        return;
    const auto key = keys.front();
    if (isMore(key))
        return;
    const bool folder = files->parentOf(key).empty();
    const auto root = selectedFolder();
    ActionMenu menu;
    if (folder)
        menu.strong(files->isOpen(key) ? _("Collapse") : _("Expand"), [this, key] { files->toggle(key); }, true);
    else
        menu.strong(_("Open"), [this, key] { shell.openFile(fs::u8path(key), false); });
    menu.action(_("Open Folder"), [this, key, folder] { shell.openFile(folder ? fs::u8path(key) : fs::u8path(key).parent_path(), true); });
    menu.line();
    if (!root.empty()) {
        const auto rules = client.settings.sharedFolderRules();
        const auto rule = std::find_if(rules.begin(), rules.end(), [&](const auto &item) { return item.path.u8string() == root; });
        if (rule != rules.end()) {
            menu.choice(_("Include Subfolders"), rule->recursive, [this, next = *rule]() mutable {
                next.recursive = !next.recursive;
                client.settings.setSharedFolderRule(next);
                client.refreshShares();
            });
            menu.action(_("File Types In This Folder..."), [this, next = *rule]() mutable {
                if (chooseFileTypes(this, next.extensions)) {
                    client.settings.setSharedFolderRule(next);
                    client.refreshShares();
                }
            });
        }
        menu.action(_("Un-share Folder"), [this] { removeFolder(); });
        menu.line();
    }
    menu.action(_("Copy Information"), [this] { copyToClipboard(files->copyText()); });
    files->PopupMenu(&menu);
}
