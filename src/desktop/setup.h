#pragma once

#include "pages.h"

// A draft of the configuration. The wizard and the Settings window edit the
// draft with the same pages. Nothing is stored until save() succeeds, and
// save() stores everything or nothing.
struct Setup {
    ironmx::WpnProfilePreferences profile;
    ironmx::TransferPreferences transfers;
    ironmx::PrimaryPreferences primary;
    std::string incoming;
    std::vector<ironmx::SharedFolderRule> shares;
    bool sharing = false;
    Client::Announce announce;
    ironmx::Appearance appearance = ironmx::Appearance::Dark;
    Theme colours;
    bool connectOnStart = false, chatHistory = false, confirmExit = true;

    static Setup load(const Client &client);
    void save(Client &client) const; // Throws, and then nothing has changed.
};

class SetupPage : public wxPanel {
public:
    using wxPanel::wxPanel;
    virtual void load(const Setup &) {}
    // Copies the fields into the draft, or explains what is wrong.
    virtual bool accept(Setup &, wxString &) { return true; }
};

// Shows Settings on the named page. Applied changes are saved when a page is left.
void showSettings(wxWindow *parent, Client &client, Shell &shell, const char *page, std::function<void()> applied,
                  std::function<void(const Theme &)> preview);

// Returns true when the wizard was finished and saved.
bool showWizard(wxWindow *parent, Client &client, bool firstRun, std::function<void(const Theme &)> preview, bool &connectNow);
bool wizardPending(const Client &client);
void showHelp(wxWindow *parent, const char *topic = "");
