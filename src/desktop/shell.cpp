#include "shell.h"
#include "ironmx/chat_colours.h"

#include <wx/msgdlg.h>
#include <wx/stattext.h>
#include <wx/textdlg.h>
#include <wx/translation.h>

#if defined(IRONMX_GTK3_STYLE) && defined(__WXGTK__)
#include <gtk/gtk.h>
#endif

wxMenuItem *ActionMenu::action(const wxString &text, std::function<void()> run, bool enabled)
{
    auto *item = Append(wxID_ANY, text);
    item->Enable(enabled);
    Bind(wxEVT_MENU, [run = std::move(run)](wxCommandEvent &) { run(); }, item->GetId());
    return item;
}

wxMenuItem *ActionMenu::choice(const wxString &text, bool checked, std::function<void()> run)
{
    auto *item = AppendCheckItem(wxID_ANY, text);
    item->Check(checked);
    Bind(wxEVT_MENU, [run = std::move(run)](wxCommandEvent &) { run(); }, item->GetId());
    return item;
}

wxMenuItem *ActionMenu::strong(const wxString &text, std::function<void()> run, bool enabled)
{
    auto *item = action(text, std::move(run), enabled);
#if defined(IRONMX_GTK3_STYLE) && defined(__WXGTK__)
    if (auto *child = gtk_bin_get_child(GTK_BIN(item->GetMenuItem())); child && GTK_IS_LABEL(child)) {
        auto *look = pango_attr_list_new();
        pango_attr_list_insert(look, pango_attr_weight_new(PANGO_WEIGHT_BOLD));
        gtk_label_set_attributes(GTK_LABEL(child), look);
        pango_attr_list_unref(look);
    }
#endif
    return item;
}

ActionMenu *ActionMenu::submenu(const wxString &text)
{
    auto *menu = new ActionMenu;
    AppendSubMenu(menu, text);
    return menu;
}

wxString peerLabel(const Client &client, const Peer &peer)
{
    return display(ironmx::plainChat(peer.name)) + (peer.winmx() ? wxString() : "  [" + display(client.networkName(peer.server)) + "]");
}

void addUserActions(ActionMenu &menu, Client &client, Shell &shell, const Peer &peer, UserMenu parts)
{
    const bool here = peer.reachable() && !peer.name.empty();
    if (parts.browse)
        menu.action(_("Browse"), [&shell, peer] { shell.browseUser(peer); }, here);
    if (parts.message)
        menu.action(_("Send Message"), [&shell, peer] { shell.messageUser(peer); }, here);
    if (parts.whois)
        menu.action(_("Whois"), [&client, peer] { client.whois(peer); }, here);
    if (parts.hotlist)
        menu.action(_("Add To Hotlist"), [&client, peer] { client.addContact(peer, true); }, here);
    if (parts.ignore) {
        const bool ignored = client.ignored(peer);
        menu.line();
        menu.choice(_("Ignore"), ignored, [&client, peer, ignored] { client.setIgnored(peer, !ignored); })->Enable(!peer.name.empty());
    }
    if (parts.copy) {
        menu.line();
        menu.action(_("Copy User Name"), [peer] { copyToClipboard(display(peer.name)); });
    }
}

void errorBox(wxWindow *parent, const wxString &text, const wxString &title)
{
    wxMessageBox(text, title, wxOK | wxICON_WARNING, parent);
}

bool askBox(wxWindow *parent, const wxString &text, const wxString &title)
{
    return wxMessageBox(text, title, wxYES_NO | wxNO_DEFAULT | wxICON_QUESTION, parent) == wxYES;
}

wxString promptBox(wxWindow *parent, const wxString &text, const wxString &title, const wxString &value)
{
    wxTextEntryDialog dialog(parent, text, title, value);
    return dialog.ShowModal() == wxID_OK ? dialog.GetValue().Trim(true).Trim(false) : wxString();
}

wxStaticText *label(wxWindow *parent, const wxString &text, bool bold)
{
    auto *control = new wxStaticText(parent, wxID_ANY, text);
    control->SetFont(classicFont(bold));
    return control;
}

wxString findLabel(unsigned minutes)
{
    return _("Auto Find Sources") + " - " + (minutes ? wxString::Format("%um", minutes) : wxString("N"));
}

wxString queueLabel(unsigned queue)
{
    return _("Auto Enter Queue") + " - " + (queue ? wxString::Format("%u", queue) : wxString("N"));
}

void minuteChoices(ActionMenu &menu, unsigned current, std::function<void(unsigned)> set)
{
    for (const unsigned minutes : {0u, 10u, 15u, 20u, 25u, 30u, 40u, 50u, 60u})
        menu.choice(minutes ? wxString::Format(_("Every %u min"), minutes) : _("Never"), minutes == current, [set, minutes] { set(minutes); });
}

void queueChoices(ActionMenu &menu, unsigned current, std::function<void(unsigned)> set)
{
    for (const unsigned queue : {0u, 1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u, 9u, 10u, 15u, 20u, 25u, 30u, 35u, 40u, 45u, 50u, 60u, 70u, 80u, 90u, 100u})
        menu.choice(queue ? wxString::Format("%u", queue) : _("Never"), queue == current, [set, queue] { set(queue); });
}

void automaticMenus(ActionMenu &menu, unsigned minutes, unsigned queue, std::function<void(unsigned, unsigned)> set)
{
    minuteChoices(*menu.submenu(findLabel(minutes)), minutes, [set, queue](unsigned next) { set(next, queue); });
    queueChoices(*menu.submenu(queueLabel(queue)), queue, [set, minutes](unsigned next) { set(minutes, next); });
}
