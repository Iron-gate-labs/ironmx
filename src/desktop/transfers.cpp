#include "pages.h"

#include <wx/translation.h>
#include <wx/wrapsizer.h>

#include <algorithm>

using namespace ironmx;

namespace {

int phaseInk(TransferPhase phase)
{
    switch (phase) {
    case TransferPhase::Receiving: case TransferPhase::Sending: return Active;
    case TransferPhase::Verifying: case TransferPhase::WaitingReply: case TransferPhase::Connecting:
    case TransferPhase::WaitingIncoming: return Pending;
    case TransferPhase::LocallyQueued: return LocallyQueued;
    case TransferPhase::RemotelyQueued: return RemotelyQueued;
    case TransferPhase::Busy: return RemoteBusy;
    case TransferPhase::Complete: return Complete;
    default: return Stopped;
    }
}

wxString rateText(std::uint64_t rate) { return rate ? wxString::Format("%.2f", rate / 1024.0) : wxString(); }

wxString timeLeft(std::uint64_t remaining, std::uint64_t rate) { return rate ? duration(remaining / rate) : wxString(); }

Cell bytesCell(std::uint64_t done, std::uint64_t size)
{
    return {wxString::Format(_("%s of %s"), grouped(done), grouped(size)), -1, static_cast<double>(size)};
}

Cell statusCell(TransferPhase phase, const std::string &text, std::uint64_t done, std::uint64_t size)
{
    if ((phase == TransferPhase::Receiving || phase == TransferPhase::Sending) && size) {
        Cell cell(wxString::Format("%d%%", static_cast<int>(done * 100 / size)), phaseInk(phase));
        cell.progress = static_cast<double>(done) / static_cast<double>(size);
        return cell;
    }
    return {display(text), phaseInk(phase)};
}

} // namespace

TransfersView::TransfersView(wxWindow *parent, Client &owner, Shell &host) : wxPanel(parent), client(owner), shell(host)
{
    auto *layout = new wxBoxSizer(wxVERTICAL);
    SetSizer(layout);
    split = new wxSplitterWindow(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxSP_LIVE_UPDATE | wxSP_3DSASH);
    layout->Add(split, 1, wxEXPAND);

    auto *top = new wxPanel(split);
    auto *downs = new wxBoxSizer(wxVERTICAL);
    top->SetSizer(downs);
    auto *first = new wxWrapSizer(wxHORIZONTAL), *second = new wxWrapSizer(wxHORIZONTAL);
    const auto button = [](wxPanel *panel, wxSizer *bar, const wxString &text, std::function<void()> run) {
        auto *item = new ClassicButton(panel, text, std::move(run));
        bar->Add(item, 0, wxRIGHT | wxBOTTOM, 2);
        return item;
    };
    button(top, first, _("Clear Complete"), [this] { client.clearCompleted(); tick(); });
    button(top, first, _("Load Incomplete"), [this] { client.loadIncomplete(); tick(); });
    button(top, first, _("Purge Users"), [this] {
        // Remove the sources that are not doing anything for the chosen files.
        for (const auto &[key, item] : downRows) {
            const auto chosen = groups();
            if (!chosen.empty() && std::find(chosen.begin(), chosen.end(), item.row.id) == chosen.end())
                continue;
            if (!item.server)
                for (const auto &source : item.row.sources)
                    if (source.phase == TransferPhase::Failed || source.phase == TransferPhase::Mismatch)
                        client.removeSource(item.row.id, source.id);
        }
        tick();
    })->SetToolTip(_("Remove users that failed from the selected downloads, or from all of them"));
    button(top, first, _("Queuing..."), [this] { shell.openSettings("queuing"); });
    button(top, first, _("Options..."), [this] { shell.openSettings("transfers"); });
    button(top, first, _("Open Incoming Files Folder"), [this] {
        if (!client.incomingFolder().empty() || shell.chooseIncomingFolder())
            shell.openFile(client.incomingFolder(), true);
    });
    chosenDown.push_back(button(top, second, _("Cancel"), [this] { each([this](auto id) { client.cancel(id); }); }));
    chosenDown.push_back(button(top, second, _("Clear"), [this] { each([this](auto id) {
        if (!client.clearDownload(id)) { client.cancel(id); client.clearDownload(id); } }); }));
    chosenDown.push_back(button(top, second, _("Retry"), [this] {
        std::int64_t group = 0;
        const auto keys = down->selection();
        bool one = false;
        for (const auto &key : keys)
            if (const auto *source = sourceFor(key, &group)) { client.retrySource(group, source->id, false); one = true; }
        if (!one)
            each([this](auto id) { client.retry(id); });
        tick();
    }));
    chosenDown.push_back(button(top, second, _("Find Sources Now"), [this] { each([this](auto id) { client.findSources(id); }); }));
    findButton = button(top, second, findLabel(0), [this] {
        ActionMenu menu;
        const auto chosen = groups();
        const auto item = downRows.find("d" + std::to_string(chosen.empty() ? 0 : chosen.front()));
        minuteChoices(menu, item == downRows.end() ? 0 : item->second.row.findMinutes, [this](unsigned minutes) {
            each([&](auto id) { client.setAutomatic(id, minutes, downRows.at("d" + std::to_string(id)).row.enterQueue); }); });
        findButton->popup(menu);
    });
    queueButton = button(top, second, queueLabel(100), [this] {
        ActionMenu menu;
        const auto chosen = groups();
        const auto item = downRows.find("d" + std::to_string(chosen.empty() ? 0 : chosen.front()));
        queueChoices(menu, item == downRows.end() ? 0 : item->second.row.enterQueue, [this](unsigned queue) {
            each([&](auto id) { client.setAutomatic(id, downRows.at("d" + std::to_string(id)).row.findMinutes, queue); }); });
        queueButton->popup(menu);
    });
    chosenDown.push_back(findButton);
    chosenDown.push_back(queueButton);
    downs->Add(first, 0, wxEXPAND | wxLEFT | wxTOP, 2);
    downs->Add(second, 0, wxEXPAND | wxLEFT, 2);
    down = new ClassicList(top, _("Downloads"), {{_("File"), 260}, {_("User  -  AFS  -  AEQ"), 165}, {_("Speed"), 64}, {_("Bytes"), 150},
                                                 {_("Status"), 175}, {_("K/s"), 50, true}, {_("Time Left"), 65, true}});
    down->remember(client.settings, "cols3-downloads");
    downs->Add(down, 1, wxEXPAND | wxLEFT | wxRIGHT, 2);
    downText = label(top, "");
    downs->Add(downText, 0, wxEXPAND | wxALL, 3);

    auto *bottom = new wxPanel(split);
    auto *ups = new wxBoxSizer(wxVERTICAL);
    bottom->SetSizer(ups);
    auto *third = new wxWrapSizer(wxHORIZONTAL);
    button(bottom, third, _("Clear Complete"), [this] { client.clearUploads(true); tick(); });
    button(bottom, third, _("Clear Incomplete"), [this] { client.clearUploads(false); tick(); });
    chosenUp.push_back(button(bottom, third, _("Cancel"), [this] { for (const auto &item : chosenUploads()) client.cancelUpload(item); tick(); }));
    chosenUp.push_back(button(bottom, third, _("Clear"), [this] { for (const auto &item : chosenUploads()) { client.cancelUpload(item); client.clearUpload(item); } tick(); }));
    button(bottom, third, _("Queuing..."), [this] { shell.openSettings("queuing"); });
    button(bottom, third, _("Options..."), [this] { shell.openSettings("transfers"); });
    ups->Add(third, 0, wxEXPAND | wxLEFT | wxTOP, 2);
    up = new ClassicList(bottom, _("Uploads"), {{_("File"), 260}, {_("User"), 165}, {_("Speed"), 64}, {_("Bytes"), 150},
                                               {_("Status"), 175}, {_("K/s"), 50, true}, {_("Time Left"), 65, true}});
    up->setFlat(true);
    up->remember(client.settings, "cols3-uploads");
    ups->Add(up, 1, wxEXPAND | wxLEFT | wxRIGHT, 2);
    upText = label(bottom, "");
    ups->Add(upText, 0, wxEXPAND | wxALL, 3);

    split->SetMinimumPaneSize(FromDIP(90));
    split->SetSashGravity(0.6);
    split->SplitHorizontally(top, bottom);
    split->Bind(wxEVT_SIZE, [this, placed = false](wxSizeEvent &event) mutable { // The first real height decides.
        event.Skip();
        if (placed || event.GetSize().y < FromDIP(250))
            return;
        placed = true;
        long position = event.GetSize().y * 60 / 100;
        display(client.settings.desktopLayout("split-transfers")).ToLong(&position);
        CallAfter([this, position] { split->SetSashPosition(static_cast<int>(position)); });
    });
    split->Bind(wxEVT_SPLITTER_SASH_POS_CHANGED, [this](wxSplitterEvent &event) {
        client.settings.setDesktopLayout("split-transfers", std::to_string(event.GetSashPosition()));
        event.Skip();
    });
    down->onSelect = [this] { refreshButtons(); };
    up->onSelect = [this] { refreshButtons(); };
    down->onMenu = [this] { downMenu(); };
    up->onMenu = [this] { upMenu(); };
    down->onActivate = [this](const std::string &key) {
        const auto found = downRows.find(key);
        if (found != downRows.end() && found->second.row.phase == TransferPhase::Complete)
            shell.openFile(std::filesystem::u8path(found->second.row.destination), false);
        else if (found != downRows.end() && !down->childrenOf(key).empty())
            down->toggle(key);
        else
            each([this](auto id) { client.retry(id); });
    };
    tick();
}

const WpnSourceRow *TransfersView::sourceFor(const std::string &key, std::int64_t *group) const
{
    const auto parent = down->parentOf(key);
    const auto found = downRows.find(parent.empty() ? key : parent);
    if (found == downRows.end())
        return nullptr;
    if (group)
        *group = found->second.row.id;
    const auto &sources = found->second.row.sources;
    if (parent.empty())
        return nullptr;
    for (const auto &source : sources)
        if (key == "s" + std::to_string(source.id))
            return &source;
    return nullptr;
}

std::vector<std::int64_t> TransfersView::groups() const
{
    std::vector<std::int64_t> result;
    for (const auto &key : down->selection()) {
        const auto parent = down->parentOf(key);
        const auto id = std::strtoll((parent.empty() ? key : parent).c_str() + 1, nullptr, 10);
        if (std::find(result.begin(), result.end(), id) == result.end())
            result.push_back(id);
    }
    return result;
}

std::vector<UploadItem> TransfersView::chosenUploads() const
{
    std::vector<UploadItem> result;
    for (const auto &key : up->selection())
        if (const auto found = upRows.find(key); found != upRows.end())
            result.push_back(found->second);
    return result;
}

void TransfersView::each(const std::function<void(std::int64_t)> &run)
{
    for (const auto id : groups())
        run(id);
    tick();
}

void TransfersView::tick()
{
    pendingDelete.erase(std::remove_if(pendingDelete.begin(), pendingDelete.end(), [this](auto id) {
        const auto rows = client.downloads();
        return client.deleteDownload(id) || std::none_of(rows.begin(), rows.end(), [id](const auto &item) { return item.row.id == id; });
    }), pendingDelete.end());
    downRows.clear();
    upRows.clear();
    std::unordered_set<std::string> keep;
    std::set<std::string> users;
    receiving = sending = 0;
    downRate = upRate = 0;
    for (auto &item : client.downloads()) {
        const auto key = "d" + std::to_string(item.row.id);
        const auto &row = item.row;
        keep.insert(key);
        wxString who;
        if (row.sources.size() == 1)
            who = display(row.sources[0].user) + "  -  ";
        else if (row.sources.size() > 1)
            who = wxString::Format(_("%zu users"), row.sources.size()) + "  -  ";
        who += (row.findMinutes ? wxString::Format("%um", row.findMinutes) : wxString("N")) + "  -  " +
               (row.enterQueue ? wxString::Format("%u", row.enterQueue) : wxString("N"));
        const int line = row.sources.size() == 1 ? row.sources[0].lineType : -1;
        const auto name = wxString::FromUTF8(std::filesystem::u8path(row.destination).filename().u8string());
        const auto colour = phaseInk(row.phase);
        down->set(key, {name, who, {lineName(line), line >= 0 ? lineInk(line) : -1, static_cast<double>(line)}, bytesCell(row.completed, row.size),
                        statusCell(row.phase, row.text, row.completed, row.size),
                        {rateText(row.bytesPerSecond), -1, static_cast<double>(row.bytesPerSecond)},
                        timeLeft(row.size - std::min(row.size, row.completed), row.bytesPerSecond)}, colour);
        if (row.sources.size() > 1)
            for (const auto &source : row.sources) {
                const auto child = "s" + std::to_string(source.id);
                keep.insert(child);
                down->set(child, {display(leafName(source.path)), display(source.user),
                                  {lineName(source.lineType), source.lineType >= 0 ? lineInk(source.lineType) : -1}, "",
                                  {display(source.text), phaseInk(source.phase)}, rateText(source.bytesPerSecond), ""}, phaseInk(source.phase), key);
            }
        if (row.phase == TransferPhase::Receiving) {
            ++receiving;
            downRate += row.bytesPerSecond;
            for (const auto &source : row.sources)
                if (source.phase == TransferPhase::Receiving)
                    users.insert(source.user);
        }
        downRows.emplace(key, std::move(item));
    }
    down->retain(keep);
    keep.clear();
    std::set<std::string> takers;
    for (auto &item : client.uploads()) {
        const auto key = "u" + std::to_string(item.server) + "/" + std::to_string(item.row.id);
        const auto &row = item.row;
        keep.insert(key);
        up->set(key, {display(leafName(row.path)), peerLabel(client, {item.server, row.user, row.peerId}),
                      {lineName(row.lineType), row.lineType >= 0 ? lineInk(row.lineType) : -1, static_cast<double>(row.lineType)},
                      bytesCell(row.position, row.size), statusCell(row.phase, row.text, row.position, row.size),
                      {rateText(row.bytesPerSecond), -1, static_cast<double>(row.bytesPerSecond)},
                      timeLeft(row.size - std::min(row.size, row.position), row.bytesPerSecond)}, phaseInk(row.phase));
        if (row.phase == TransferPhase::Sending) {
            ++sending;
            upRate += row.bytesPerSecond;
            takers.insert(row.user);
        }
        upRows.emplace(key, std::move(item));
    }
    up->retain(keep);
    const auto set = [](wxStaticText *control, const wxString &text) { if (control->GetLabel() != text) control->SetLabel(text); };
    set(downText, wxString::Format(_("%u downloads from %zu users at %s bytes per second total"), receiving, users.size(), grouped(downRate)));
    set(upText, wxString::Format(_("%u uploads to %zu users at %s bytes per second total"), sending, takers.size(), grouped(upRate)));
    refreshButtons();
}

void TransfersView::refreshButtons()
{
    const auto chosen = groups();
    for (auto *button : chosenDown)
        button->Enable(!chosen.empty());
    const bool uploads = !up->selection().empty();
    for (auto *button : chosenUp)
        button->Enable(uploads);
    if (!chosen.empty())
        if (const auto item = downRows.find("d" + std::to_string(chosen.front())); item != downRows.end()) {
            findButton->SetLabel(findLabel(item->second.row.findMinutes));
            queueButton->SetLabel(queueLabel(item->second.row.enterQueue));
        }
}

void TransfersView::downMenu()
{
    const auto chosen = groups();
    if (chosen.empty())
        return;
    const auto &item = downRows.at("d" + std::to_string(chosen.front()));
    const auto &row = item.row;
    const auto keys = down->selection();
    std::int64_t group = 0;
    const auto *source = sourceFor(keys.front(), &group);
    if (!source && row.sources.size() == 1)
        source = &row.sources.front();
    ActionMenu menu;
    const bool complete = row.phase == TransferPhase::Complete;
    if (source && !complete) {
        menu.action(_("Retry"), [this, id = row.id, from = source->id] { client.retrySource(id, from, false); tick(); });
        menu.action(_("Enter Remote Queue"), [this, id = row.id, from = source->id] { client.retrySource(id, from, true); tick(); }, !item.server);
        menu.line();
    } else if (!complete) {
        menu.action(_("Retry"), [this] { each([this](auto id) { client.retry(id); }); });
        menu.line();
    }
    menu.action(_("Cancel"), [this] { each([this](auto id) { client.cancel(id); }); }, !complete);
    menu.action(_("Clear"), [this] { each([this](auto id) { if (!client.clearDownload(id)) { client.cancel(id); client.clearDownload(id); } }); });
    menu.line();
    menu.action(_("Delete File"), [this] {
        if (!askBox(this, _("Delete the partly downloaded data of the selected files? This cannot be undone."), _("Delete File")))
            return;
        each([this](auto id) { client.cancel(id); if (!client.deleteDownload(id)) pendingDelete.push_back(id); });
    }, !complete);
    menu.line();
    menu.action(_("Find Sources Now"), [this] { each([this](auto id) { client.findSources(id); }); }, !item.server && !complete);
    automaticMenus(menu, row.findMinutes, row.enterQueue, [this](unsigned minutes, unsigned queue) {
        each([&](auto id) { client.setAutomatic(id, minutes, queue); }); });
    menu.line();
    menu.action(_("Search For Alternates..."), [this, hash = row.legacyHash] { shell.searchFor("hash:" + display(hash), true); }, !item.server);
    menu.action(_("Search For Similar..."), [this, name = std::filesystem::u8path(row.destination).stem().u8string()] {
        auto words = wxString::FromUTF8(name);
        for (const char *mark : {"_", "-", ".", "(", ")", "[", "]", "+", "&", ","})
            words.Replace(mark, " ");
        while (words.Replace("  ", " ")) {}
        shell.searchFor(words.Trim(), false);
    });
    menu.line();
    menu.action(_("Open"), [this, file = row.destination] { shell.openFile(std::filesystem::u8path(file), false); }, complete);
    menu.action(_("Open Folder"), [this, file = row.destination] { shell.openFile(std::filesystem::u8path(file).parent_path(), true); });
    if (source) {
        menu.line();
        addUserActions(menu, client, shell, {item.server, source->user, source->peerId}, {true, true, true, true, true, false});
    }
    menu.line();
    menu.action(_("Copy Information"), [this] { copyToClipboard(down->copyText()); });
    down->PopupMenu(&menu);
}

void TransfersView::upMenu()
{
    const auto chosen = chosenUploads();
    if (chosen.empty())
        return;
    const auto &first = chosen.front();
    const bool queued = first.row.phase == TransferPhase::LocallyQueued;
    ActionMenu menu;
    menu.action(_("Start Transfer"), [this, chosen] { for (const auto &item : chosen) client.startUpload(item); tick(); }, queued);
    menu.action(_("Cancel"), [this, chosen] { for (const auto &item : chosen) client.cancelUpload(item); tick(); }, queued || transferRunning(first.row.phase));
    menu.action(_("Clear"), [this, chosen] { for (const auto &item : chosen) { client.cancelUpload(item); client.clearUpload(item); } tick(); });
    menu.line();
    addUserActions(menu, client, shell, {first.server, first.row.user, first.row.peerId}, {true, true, true, true, true, false});
    menu.line();
    menu.action(_("Copy Information"), [this] { copyToClipboard(up->copyText()); });
    up->PopupMenu(&menu);
}
