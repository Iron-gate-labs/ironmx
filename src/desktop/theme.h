#pragma once

#include "ironmx/chat_colours.h"
#include "ironmx/settings.h"

#include <wx/bitmap.h>
#include <wx/colour.h>
#include <wx/font.h>
#include <wx/string.h>
#include <wx/window.h>

#include <array>
#include <string>

// Colours are chosen by meaning. Every control asks for a role when it paints,
// so a new colour scheme needs a repaint and nothing else.
enum Ink : int {
    Chrome, ChromeInk, Surface, Text, Indicator, Selected, SelectedText,
    ChatInk, ChatNameInk, ChatActionInk, ChatEnteredInk, ChatLeftInk, ChatMotdInk, ChatTopicInk, ChatServerInk, ChatNoteInk,
    MatchesIncomplete, CanBeAdded, NowDownloading, SpeedFast, SpeedMedium, SpeedSlow, SlotsFree,
    Stopped, RemoteBusy, LocallyQueued, RemotelyQueued, Pending, Active, Complete, Progress, TreeButton,
    UserOnline, UserOffline, GraphDown, GraphUp, GraphNetwork, GraphOther,
    InkCount,
    ChatCode = 1000 // Plus a published chat colour index.
};

struct Theme {
    std::array<wxColour, InkCount> inks;
    int points = 8;
    bool native = false; // Plain system colours around the classic layout.
};

const char *inkName(int ink);   // Stable name used in colour files.
wxString inkLabel(int ink);
Theme classicTheme(ironmx::Appearance appearance);
bool readTheme(const std::string &data, Theme &theme);
std::string writeTheme(const Theme &theme);

const Theme &theme();
void setTheme(const Theme &next, wxWindow &top);
Theme savedTheme(const ironmx::Settings &settings);

wxColour ink(int role);
// The same role, moved only as far as needed to be read on this background.
wxColour inkOn(int role, const wxColour &background);
wxFont classicFont(bool bold = false);

enum class Glyph {
    None, Networks, Shared, Chat, Search, Hotlist, Transfers, Bandwidth, Ignored, Settings, Help,
    ListChannels, Room, Message, Browse, NewSearch, Add, Remove, Refresh, Types, Media, Folder, FolderShared, Info
};
const wxBitmap &glyph(Glyph which);
wxIcon applicationIcon(int size);

// Legacy text is UTF-8 when it is well formed and Windows-1252 otherwise.
wxString display(const std::string &text);
std::string utf8(const wxString &text);
wxString grouped(std::uint64_t value);          // 5,792,882
wxString duration(std::uint64_t seconds);       // 3:05 or 1:02:09
wxString lineName(int type);
int lineInk(int type);
extern const char *const lineChoices[11];
