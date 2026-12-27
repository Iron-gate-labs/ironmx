#include "theme.h"

#include <wx/dcmemory.h>
#include <wx/icon.h>
#include <wx/image.h>
#include <wx/settings.h>
#include <wx/translation.h>

#if defined(IRONMX_GTK3_STYLE) && defined(__WXGTK__)
#include <gtk/gtk.h>
#endif

#include <algorithm>
#include <cmath>
#include <map>
#include <sstream>

using ironmx::Appearance;

namespace {

struct Role { const char *name; const char *label; const char *dark; const char *light; };

constexpr Role roles[InkCount] = {
    {"chrome", "Window", "#D4D0C8", "#D4D0C8"},
    {"chrome-text", "Window text", "#000000", "#000000"},
    {"background", "List and chat background", "#000000", "#FFFFFF"},
    {"text", "Ordinary text", "#FFFFFF", "#000000"},
    {"status", "Status panel text", "#FFFF00", "#FFFF00"},
    {"selected", "Selected row", "#808080", "#B4B4B4"},
    {"selected-text", "Selected text", "#FFFFFF", "#000000"},
    {"chat-text", "Chat text", "#FFFFFF", "#000000"},
    {"chat-name", "User names in chat", "#FFFF00", "#7A5A00"},
    {"chat-action", "Actions", "#FF00FF", "#A000A0"},
    {"chat-entered", "Has entered", "#80FF00", "#2F7000"},
    {"chat-left", "Has left", "#FF8080", "#B03030"},
    {"chat-motd", "Message of the day", "#80FFFF", "#006A7A"},
    {"chat-topic", "Topic", "#5050FF", "#0000C0"},
    {"chat-server", "Server and operator messages", "#FF0000", "#C00000"},
    {"chat-note", "IronMX notes in chat", "#C0C0C0", "#606060"},
    {"search-incomplete", "Matches incomplete local file", "#FFFF00", "#8A6A00"},
    {"search-addable", "Can be added to running download", "#80FFFF", "#00737F"},
    {"search-downloading", "Currently downloading", "#4080FF", "#0040A0"},
    {"speed-fast", "Fast connections", "#00FF00", "#007000"},
    {"speed-medium", "ISDN connections", "#FFFF00", "#8A6A00"},
    {"speed-slow", "Dial-up connections", "#FF0000", "#C00000"},
    {"slots-free", "Upload slots available", "#00FF00", "#007000"},
    {"transfer-stopped", "Stopped or failed", "#FF0000", "#C00000"},
    {"transfer-busy", "Remote user busy", "#FF80C0", "#B0307A"},
    {"transfer-local-queue", "Locally queued", "#FFFFFF", "#303030"},
    {"transfer-remote-queue", "Remotely queued", "#C0A0FF", "#6030B0"},
    {"transfer-pending", "Pending", "#FFFF00", "#8A6A00"},
    {"transfer-active", "Active", "#00FF00", "#007000"},
    {"transfer-complete", "Complete", "#80C0FF", "#0050A0"},
    {"progress", "Progress bar", "#0080FF", "#3090F0"},
    {"tree-button", "+ and - boxes", "#FFFFFF", "#404040"},
    {"user-online", "Hotlist, online", "#00FF00", "#007000"},
    {"user-offline", "Hotlist, offline", "#FF0000", "#C00000"},
    {"graph-download", "Download graph", "#00FF00", "#008000"},
    {"graph-upload", "Upload graph", "#FF0000", "#D00000"},
    {"graph-winmx", "WinMX network traffic graph", "#FFFF00", "#A07800"},
    {"graph-other", "Graph grid", "#404040", "#D0D0D0"},
};

Theme current;
wxFont plain, strong;
std::map<std::uint64_t, wxColour> adjusted;

double luminance(const wxColour &colour)
{
    const auto part = [](unsigned char raw) {
        const auto value = raw / 255.0;
        return value <= 0.03928 ? value / 12.92 : std::pow((value + 0.055) / 1.055, 2.4);
    };
    return 0.2126 * part(colour.Red()) + 0.7152 * part(colour.Green()) + 0.0722 * part(colour.Blue());
}

double contrast(const wxColour &a, const wxColour &b)
{
    const auto first = luminance(a), second = luminance(b);
    return (std::max(first, second) + 0.05) / (std::min(first, second) + 0.05);
}

std::uint32_t packed(const wxColour &colour)
{
    return static_cast<std::uint32_t>(colour.Red() << 16 | colour.Green() << 8 | colour.Blue());
}

bool readColour(const std::string &token, wxColour &colour)
{
    if (token.size() != 7 || token[0] != '#' || token.find_first_not_of("0123456789ABCDEFabcdef", 1) != token.npos)
        return false;
    colour = wxColour(wxString::FromUTF8(token));
    return colour.IsOk();
}

#if defined(IRONMX_GTK3_STYLE) && defined(__WXGTK__)
void applyStyle(wxWindow &top)
{
    static auto *provider = gtk_css_provider_new();
    auto *screen = gtk_widget_get_screen(static_cast<GtkWidget *>(top.GetHandle()));
    gtk_style_context_remove_provider_for_screen(screen, GTK_STYLE_PROVIDER(provider));
    const auto font = wxString::Format("* { font-family: \"Liberation Sans\", \"Arimo\", \"Arial\", sans-serif; font-size: %dpt; }", current.points);
    if (current.native) {
        gtk_css_provider_load_from_data(provider, font.utf8_string().c_str(), -1, nullptr);
        gtk_style_context_add_provider_for_screen(screen, GTK_STYLE_PROVIDER(provider), GTK_STYLE_PROVIDER_PRIORITY_USER - 1);
        return;
    }
    const auto html = [](const wxColour &colour) { return colour.GetAsString(wxC2S_HTML_SYNTAX); };
    const auto chrome = html(ink(Chrome)), text = html(ink(ChromeInk)),
               light = html(ink(Chrome).ChangeLightness(170)), dark = html(ink(Chrome).ChangeLightness(55)),
               grey = html(ink(Chrome).ChangeLightness(78));
    wxString css = font +
        "* { background-color: @c; color: @t; border-radius: 0; text-shadow: none; -gtk-icon-shadow: none; "
        "  outline-offset: -3px; }"
        "button { background: @c; color: @t; border: 1px solid; border-color: @l @d @d @l; "
        "  min-height: 15px; padding: 2px 6px; box-shadow: none; }"
        "button:active, button:checked { border-color: @d @l @l @d; }"
        "button:focus { outline: 1px dotted @d; }"
        "button:disabled, button:disabled label, label:disabled, checkbutton:disabled label { color: #7C7A74; }"
        "entry, spinbutton, spinbutton entry { background: #FFFFFF; color: #000000; border: 1px solid; "
        "  border-color: @d @l @l @d; min-height: 17px; padding: 1px 3px; box-shadow: none; }"
        "entry selection, textview text selection { background-color: #000080; color: #FFFFFF; }"
        "entry:disabled, spinbutton:disabled, spinbutton:disabled entry { background: @c; color: #7C7A74; }"
        "spinbutton { padding: 0; } spinbutton entry { border: none; }"
        "spinbutton button { min-height: 0; min-width: 13px; padding: 0; -gtk-icon-transform: scale(0.7); }"
        "undershoot, overshoot { background: none; border: none; }"
        "textview, textview text { background: #FFFFFF; color: #000000; }"
        "treeview, treeview.view, list, list row { background-color: #FFFFFF; color: #000000; }"
        "row *, placessidebar * { background-color: transparent; } placessidebar row { padding: 0; min-height: 20px; border: none; }"
        "treeview:selected, row:selected, row:selected label { background-color: #000080; color: #FFFFFF; }"
        "check, radio { background: #FFFFFF; color: #000000; border: 1px solid; border-color: @d @l @l @d; "
        "  min-width: 11px; min-height: 11px; box-shadow: none; }"
        "radio { border-radius: 7px; }"
        "menu, .menu, menubar, menuitem { background-color: @c; color: @t; }"
        "menu { border: 1px solid; border-color: @l @d @d @l; padding: 1px; }"
        "menuitem { padding: 2px 6px; min-height: 13px; }"
        "menu separator { min-height: 1px; margin: 3px 1px; padding: 0; background: @d; border-bottom: 1px solid @l; }"
        "menuitem:hover, menuitem:hover label { background-color: #000080; color: #FFFFFF; }"
        "menuitem:disabled, menuitem:disabled label { color: #7C7A74; }"
        "scrollbar { background-color: @g; border: none; -GtkScrollbar-has-backward-stepper: true; "
        "  -GtkScrollbar-has-forward-stepper: true; }"
        "scrollbar slider { background: @c; border: 1px solid; border-color: @l @d @d @l; border-radius: 0; margin: 0; "
        "  min-width: 13px; min-height: 13px; }"
        "scrollbar button { border: 1px solid; border-color: @l @d @d @l; padding: 0; min-width: 13px; min-height: 13px; }"
        "scale trough { background: @g; border: 1px solid; border-color: @d @l @l @d; }"
        "scale slider { background: @c; border: 1px solid; border-color: @l @d @d @l; min-width: 9px; min-height: 17px; }"
        "frame > border { border: 1px solid @d; border-radius: 0; }"
        "colorswatch, colorswatch *, colorchooser * { background-color: transparent; }"
        "tooltip, tooltip label { background-color: #FFFFE1; color: #000000; }";
    css.Replace("@c", chrome);
    css.Replace("@t", text);
    css.Replace("@l", light);
    css.Replace("@d", dark);
    css.Replace("@g", grey);
    gtk_css_provider_load_from_data(provider, css.utf8_string().c_str(), -1, nullptr);
    gtk_style_context_add_provider_for_screen(screen, GTK_STYLE_PROVIDER(provider), GTK_STYLE_PROVIDER_PRIORITY_USER - 1);
}
#endif

void setFonts(wxWindow &window)
{
    if (!window.GetFont().IsOk() || window.GetFont().GetWeight() < wxFONTWEIGHT_BOLD)
        window.SetFont(plain);
    else
        window.SetFont(strong);
    window.SetBackgroundColour(ink(Chrome));
    for (auto *child : window.GetChildren())
        setFonts(*child);
    window.InvalidateBestSize();
    window.Refresh();
}

} // namespace

const char *inkName(int role) { return roles[role].name; }
wxString inkLabel(int role) { return wxGetTranslation(wxString::FromUTF8(roles[role].label)); }

Theme classicTheme(Appearance appearance)
{
    Theme result;
    for (int i = 0; i < InkCount; ++i)
        result.inks[i] = wxColour(appearance == Appearance::Classic ? roles[i].light : roles[i].dark);
    result.native = appearance == Appearance::System;
    return result;
}

bool readTheme(const std::string &data, Theme &result)
{
    if (data.size() > 4096)
        return false;
    std::istringstream input(data);
    std::string identifier, token;
    if (!(input >> identifier))
        return false;
    Theme read = classicTheme(Appearance::Dark);
    if (identifier == "IRONMX-COLOURS-3") {
        while (input >> token) {
            if (token == "font-size") {
                if (!(input >> read.points) || read.points < 7 || read.points > 20)
                    return false;
                continue;
            }
            const auto role = std::find_if(std::begin(roles), std::end(roles), [&](const Role &item) { return token == item.name; });
            wxColour colour;
            if (!(input >> token) || !readColour(token, colour))
                return false;
            if (role != std::end(roles)) // A later version may add names.
                read.inks[static_cast<std::size_t>(role - std::begin(roles))] = colour;
        }
        result = read;
        return true;
    }
    const int count = identifier == "IRONMX-COLOURS-1" ? 8 : identifier == "IRONMX-COLOURS-2" ? 11 : 0;
    if (!count)
        return false;
    std::array<wxColour, 11> old;
    for (int i = 0; i < count; ++i)
        if (!(input >> token) || !readColour(token, old[i]))
            return false;
    if (!(input >> read.points) || read.points < 8 || read.points > 20 || (input >> token))
        return false;
    // The old order was: chrome, ink, surface, text, chat, status, selection, transfer, selection text, graphs.
    const auto points = read.points;
    if (luminance(old[2]) > 0.4)
        read = classicTheme(Appearance::Classic);
    read.points = points;
    read.inks[Chrome] = old[0];
    read.inks[ChromeInk] = old[1];
    read.inks[Surface] = old[2];
    read.inks[Text] = old[3];
    read.inks[ChatInk] = old[4];
    read.inks[Indicator] = old[5];
    read.inks[Selected] = old[6];
    read.inks[Active] = old[7];
    if (count == 11) {
        read.inks[SelectedText] = old[8];
        read.inks[GraphDown] = old[9];
        read.inks[GraphUp] = old[10];
    }
    result = read;
    return true;
}

std::string writeTheme(const Theme &value)
{
    std::ostringstream output;
    output << "IRONMX-COLOURS-3\n";
    for (int i = 0; i < InkCount; ++i)
        output << roles[i].name << ' ' << value.inks[i].GetAsString(wxC2S_HTML_SYNTAX).utf8_string() << '\n';
    output << "font-size " << value.points << '\n';
    return output.str();
}

const Theme &theme() { return current; }

Theme savedTheme(const ironmx::Settings &settings)
{
    const auto appearance = settings.load().appearance;
    Theme result = classicTheme(appearance);
    if (appearance == Appearance::Custom)
        readTheme(settings.desktopLayout("colour-scheme"), result);
    return result;
}

void setTheme(const Theme &next, wxWindow &top)
{
    current = next;
    if (next.native) {
        // The host's window colours. Lists keep their classic colours.
        current.inks[Chrome] = wxSystemSettings::GetColour(wxSYS_COLOUR_BTNFACE);
        current.inks[ChromeInk] = wxSystemSettings::GetColour(wxSYS_COLOUR_BTNTEXT);
    }
    adjusted.clear();
    plain = wxFont(wxFontInfo(current.points).Family(wxFONTFAMILY_SWISS).FaceName("Liberation Sans"));
    strong = plain.Bold();
#if defined(IRONMX_GTK3_STYLE) && defined(__WXGTK__)
    applyStyle(top);
#endif
    top.Freeze();
    setFonts(top);
    top.Layout();
    top.Thaw();
}

wxColour ink(int role)
{
    if (role >= 0 && role < InkCount)
        return current.inks[static_cast<std::size_t>(role)];
    if (role > ChatCode) {
        // The first eight published colours are roles that people can change.
        const auto index = role - ChatCode;
        if (index <= ironmx::ChatServer)
            return current.inks[static_cast<std::size_t>(ChatInk + index - 1)];
        if (const auto value = ironmx::chatColourValue(index))
            return wxColour(*value >> 16 & 255, *value >> 8 & 255, *value & 255);
    }
    return current.inks[Text];
}

wxColour inkOn(int role, const wxColour &background)
{
    auto colour = ink(role);
    const auto key = static_cast<std::uint64_t>(packed(colour)) << 24 | packed(background);
    if (const auto found = adjusted.find(key); found != adjusted.end())
        return found->second;
    if (adjusted.size() > 4096)
        adjusted.clear();
    const auto target = luminance(background) < 0.3 ? 255 : 0;
    auto result = colour;
    for (int step = 1; step <= 20 && contrast(result, background) < 3.0; ++step) {
        const auto mix = [&](unsigned char part) {
            return static_cast<unsigned char>(part + (target - part) * step / 20);
        };
        result = wxColour(mix(colour.Red()), mix(colour.Green()), mix(colour.Blue()));
    }
    return adjusted[key] = result;
}

wxFont classicFont(bool bold)
{
    if (!plain.IsOk()) {
        plain = wxFont(wxFontInfo(8).Family(wxFONTFAMILY_SWISS).FaceName("Liberation Sans"));
        strong = plain.Bold();
    }
    return bold ? strong : plain;
}

// Original IronMX pixel art, 16 by 16. No image from another program was used.
const wxBitmap &glyph(Glyph which)
{
    using Art = std::array<const char *, 16>;
    static const std::map<Glyph, Art> art{
        {Glyph::Networks, {"                "," kkkkkkkkk      "," kLLLLLLLk      "," kLbbbbbLk      "," kLbcccbLk      "," kLbbbbbLk      "," kLLLLLLLk      "," kkkkkkkkk      ","    kGk kkkkkkk "," kkkkkkkkLLLLLk ","     k  kLbbbLk ","     k  kLbbbLk ","     kkkkLLLLLk ","        kkkkkkk ","         kGGGk  ","                "}},
        {Glyph::Shared, {"                ","                ","  kkkkk         "," kyyyyyk        "," kyYYYyykkkkkk  "," kyYYYYYYYYYYyk "," kyYYYYYYYYYYyk "," kykkkkkkkkkkkkk"," kykyyyyyyyyyyk "," kkyyyyyyyyyyyk "," kkyyyyyyyyyyk  "," kyyyyyyyyyyyk  "," kyyyyyyyyyyk   "," kkkkkkkkkkkk   ","                ","                "}},
        {Glyph::Chat, {"                ","   kkkkkkkkk    ","  kwwwwwwwwwk   "," kwwwwwwwwwwwk  "," kwwbbbbbbbwwk  "," kwwwwwwwwwwwk  "," kwwbbbbbwwwwk  "," kwwwwwwwwwwwk  "," kwwbbbbbbwwwk  ","  kwwwwwwwwwk   ","   kkkkkwwkk    ","       kwwk     ","        kwk     ","         kk     ","                ","                "}},
        {Glyph::Search, {"                ","    kkkk        ","   kCCCCk       ","  kCwwCCCk      "," kCwwCCCCCk     "," kCwCCCCCCk     "," kCCCCCCCCk     "," kCCCCCCCCk     ","  kCCCCCCk      ","   kCCCCkbk     ","    kkkkkbbk    ","         kbbk   ","          kbbk  ","           kbbk ","            kk  ","                "}},
        {Glyph::Hotlist, {"                ","      r   r     ","     ro  ro     ","    roo rooo    ","    royorooor   ","   royyooyyor   ","   royYYyYYyor  ","  kkkkkkkkkkkk  ","  kwwwwwwwwwwk  ","  kwbwbbbbbwwk  ","  kwwwwwwwwwwk  ","  kwbwbbbbwwwk  ","  kwwwwwwwwwwk  ","  kkkkkkkkkkkk  ","                ","                "}},
        {Glyph::Transfers, {"                ","    g     rrr   ","   ggg    rrr   ","  ggggg   rrr   "," ggggggg  rrr   ","   ggg    rrr   ","   ggg    rrr   ","   ggg    rrr   ","   ggg    rrr   ","   ggg    rrr   ","   ggg  rrrrrrr ","   ggg   rrrrr  ","   ggg    rrr   ","   ggg     r    ","                ","                "}},
        {Glyph::Bandwidth, {"                "," k              "," k        b     "," k       bbb    "," k   r   bbb    "," k  rrr bbbbb   "," k  rrr bbbbb   "," k rrrrrbbbbbb  "," k rrrrrrbbbbb  "," krrrrrrrrbbbbb "," krrrrrrrrrbbbb "," krrrrrrrrrrbbb "," kkkkkkkkkkkkkk ","                ","                ","                "}},
        {Glyph::Ignored, {"                ","     rrrrrr     ","   rrr    rrr   ","  rrr      rrr  ","  rrrr      rr  "," rr  rr      rr "," rr   rr     rr "," rr    rr    rr "," rr     rr   rr "," rr      rr  rr ","  rr      rrrr  ","  rrr      rrr  ","   rrr    rrr   ","     rrrrrr     ","                ","                "}},
        {Glyph::Settings, {"                ","  kk      kkk   "," kGGk    kGGk   "," kkGGk  kGGk    ","   kGGkkGGk  k  ","    kGGGGk  kGk ","     kGGk  kGGk ","    kGGGGkkGGk  ","   kGGkkGGGGk   ","  kGGk  kGGk    "," kGGk  kGGGGk   ","kGGk    kkkGGk  ","kGk       kGGk  "," k         kk   ","                ","                "}},
        {Glyph::Help, {"                ","     kkkkkk     ","    kyyyyyyk    ","   kyyykkyyyk   ","   kyyk  kyyk   ","   kkkk  kyyk   ","        kyyyk   ","       kyyyk    ","      kyyyk     ","      kyyk      ","      kkkk      ","                ","      kkkk      ","      kyyk      ","      kkkk      ","                "}},
        {Glyph::ListChannels, {"                ","  kkkkkkkkkkk   ","  kwwwwwwwwwk   ","  kwbwbbbbwwk   ","  kwwwwwwwwwk   ","  kwbwbbbbbwk   ","  kwwwwwwwwwk   ","  kwbwbbbwwwk   ","  kwwwwwwwwwk   ","  kwbwbbbbwwk   ","  kwwwwwwwwwk   ","  kwbwbbbbbwk   ","  kwwwwwwwwwk   ","  kkkkkkkkkkk   ","                ","                "}},
        {Glyph::Room, {"                ","    kk  kk      ","    kk  kk      ","    kk  kk      "," kkkkkkkkkkkk   "," kkkkkkkkkkkk   ","    kk  kk      ","    kk  kk      ","    kk  kk      "," kkkkkkkkkkkk   "," kkkkkkkkkkkk   ","    kk  kk      ","    kk  kk      ","    kk  kk      ","                ","                "}},
        {Glyph::Message, {"                ","                ","                "," kkkkkkkkkkkkkk "," kwkwwwwwwwwkwk "," kwwkwwwwwwkwwk "," kwwwkwwwwkwwwk "," kwwwwkwwkwwwwk "," kwwwkwkkwkwwwk "," kwwkwwwwwwkwwk "," kwkwwwwwwwwkwk "," kkkkkkkkkkkkkk ","                ","                ","                ","                "}},
        {Glyph::Browse, {"                ","  kkkk          "," kyyyyk         "," kyYYykkkkkk    "," kyYYYYYYYyk    "," kyyyyyykkkk    "," kyyyyykCCCCk   "," kyyyykCwwCCCk  "," kyyyykCwCCCCk  "," kyyyykCCCCCCk  "," kyyyyykCCCCk   "," kkkkkkkkkkkbk  ","           kbbk ","            kbk ","             k  ","                "}},
        {Glyph::NewSearch, {"          y     ","    kkkk  y  y  ","   kCCCCk  yy   ","  kCwwCCCkyyyyy "," kCwwCCCCCkyy   "," kCwCCCCCCk  y  "," kCCCCCCCCk     "," kCCCCCCCCk     ","  kCCCCCCk      ","   kCCCCkbk     ","    kkkkkbbk    ","         kbbk   ","          kbbk  ","           kbbk ","            kk  ","                "}},
        {Glyph::Add, {"                ","                ","      ggg       ","      ggg       ","      ggg       ","      ggg       ","  ggggggggggg   ","  ggggggggggg   ","  ggggggggggg   ","      ggg       ","      ggg       ","      ggg       ","      ggg       ","                ","                ","                "}},
        {Glyph::Remove, {"                ","                ","                ","                ","                ","                ","  rrrrrrrrrrr   ","  rrrrrrrrrrr   ","  rrrrrrrrrrr   ","                ","                ","                ","                ","                ","                ","                "}},
        {Glyph::Refresh, {"                ","     ggggg  g   ","   ggggggggggg  ","  ggg     gggg  ","  gg     ggggg  "," gg             "," gg             "," gg          gg "," gg          gg ","             gg ","  ggggg     gg  ","  gggg     ggg  ","  ggggggggggg   ","  g  ggggg      ","                ","                "}},
        {Glyph::Types, {"                ","  kkkkkkkkk     ","  kwwwwwwwkk    ","  kwwbbbbwwkk   ","  kwbbwwbbwwk   ","  kwwwwwbbwwk   ","  kwwwwbbwwwk   ","  kwwwbbwwwwk   ","  kwwwbbwwwwk   ","  kwwwwwwwwwk   ","  kwwwbbwwwwk   ","  kwwwbbwwwwk   ","  kwwwwwwwwwk   ","  kkkkkkkkkkk   ","                ","                "}},
        {Glyph::Media, {"                ","      kkkkkkkk  ","      kkkkkkkk  ","      kk    kk  ","      kk    kk  ","      kk    kk  ","      kk    kk  ","      kk    kk  ","      kk    kk  ","   kkkkk kkkkk  ","  kkkkkkkkkkkk  ","  kkkkk kkkkkk  ","   kkk   kkkk   ","                ","                ","                "}},
        {Glyph::Folder, {"                ","                ","  kkkk          "," kGGGGk         "," kGLLGkkkkkkk   "," kGLLLLLLLLGk   "," kGLLLLLLLLGk   "," kGLLLLLLLLGk   "," kGLLLLLLLLGk   "," kGLLLLLLLLGk   "," kGLLLLLLLLGk   "," kGGGGGGGGGGk   "," kkkkkkkkkkkk   ","                ","                ","                "}},
        {Glyph::FolderShared, {"                ","                ","  kkkk          "," kyyyyk         "," kyYYykkkkkkk   "," kyYYYYYYYYyk   "," kyYYYYYYYYyk   "," kyYYYYYYYYyk   "," kyYYYYYYYYyk   "," kyYYYYYYYYyk   "," kyYYYYYYYYyk   "," kyyyyyyyyyyk   "," kkkkkkkkkkkk   ","                ","                ","                "}},
        {Glyph::Info, {"                ","     bbbbbb     ","   bbbbwwbbbb   ","  bbbbbwwbbbbb  ","  bbbbbbbbbbbb  "," bbbbbwwwbbbbbb "," bbbbbbwwbbbbbb "," bbbbbbwwbbbbbb "," bbbbbbwwbbbbbb "," bbbbbbwwbbbbbb ","  bbbbbwwbbbbb  ","  bbbbwwwwbbbb  ","   bbbbbbbbbb   ","     bbbbbb     ","                ","                "}},
    };
    static const std::map<char, wxColour> paint{{'k', "#202020"}, {'w', "#FFFFFF"}, {'L', "#E8E8E0"}, {'G', "#8C8C84"},
        {'b', "#2048B0"}, {'c', "#60D0F0"}, {'C', "#B8E4F8"}, {'g', "#00A020"}, {'r', "#D02018"}, {'o', "#F08010"},
        {'y', "#E8B818"}, {'Y', "#FFE878"}};
    static std::map<Glyph, wxBitmap> made;
    auto &bitmap = made[which];
    if (bitmap.IsOk() || which == Glyph::None)
        return bitmap;
    wxImage image(16, 16);
    image.InitAlpha();
    const auto &rows = art.at(which);
    for (int y = 0; y < 16; ++y)
        for (int x = 0; x < 16; ++x) {
            const auto cell = paint.find(rows[static_cast<std::size_t>(y)][x]);
            if (cell != paint.end())
                image.SetRGB(x, y, cell->second.Red(), cell->second.Green(), cell->second.Blue());
            image.SetAlpha(x, y, cell == paint.end() ? 0 : 255);
        }
    bitmap = wxBitmap(image);
    return bitmap;
}

wxIcon applicationIcon(int size)
{
    wxBitmap bitmap(64, 64, 24);
    wxMemoryDC dc(bitmap);
    dc.SetBackground(wxBrush(wxColour("#FF00FF")));
    dc.Clear();
    dc.SetPen(wxPen(wxColour("#101010"), 2));
    dc.SetBrush(wxBrush(wxColour("#243447")));
    dc.DrawRoundedRectangle(2, 2, 60, 60, 10);
    dc.SetPen(wxPen(wxColour("#A3E5BB"), 5));
    const wxPoint m[] = {{12, 47}, {12, 18}, {22, 33}, {32, 18}, {32, 47}};
    dc.DrawLines(5, m);
    dc.DrawLine(38, 18, 53, 47);
    dc.DrawLine(53, 18, 38, 47);
    dc.SelectObject(wxNullBitmap);
    auto image = bitmap.ConvertToImage();
    image.SetMaskColour(255, 0, 255);
    image.Rescale(size, size, wxIMAGE_QUALITY_HIGH);
    wxIcon icon;
    icon.CopyFromBitmap(wxBitmap(image));
    return icon;
}

wxString display(const std::string &text)
{
    auto decoded = wxString::FromUTF8(text.data(), text.size());
    if (!decoded.empty() || text.empty())
        return decoded;
    static const wxCSConv legacy("windows-1252");
    decoded = wxString(text.data(), legacy, text.size());
    return decoded.empty() ? wxString::From8BitData(text.data(), text.size()) : decoded;
}

std::string utf8(const wxString &text) { return text.utf8_string(); }

wxString grouped(std::uint64_t value)
{
    auto digits = std::to_string(value);
    for (int at = static_cast<int>(digits.size()) - 3; at > 0; at -= 3)
        digits.insert(static_cast<std::size_t>(at), 1, ',');
    return digits;
}

wxString duration(std::uint64_t seconds)
{
    const auto hours = seconds / 3600, minutes = seconds / 60 % 60, rest = seconds % 60;
    return hours ? wxString::Format("%llu:%02llu:%02llu", static_cast<unsigned long long>(hours),
                                    static_cast<unsigned long long>(minutes), static_cast<unsigned long long>(rest))
                 : wxString::Format("%llu:%02llu", static_cast<unsigned long long>(minutes), static_cast<unsigned long long>(rest));
}

const char *const lineChoices[11] = {
    "Unknown", "14.4K dial-up", "28.8K dial-up", "33.6K dial-up", "56K dial-up", "64K ISDN or satellite",
    "128K ISDN", "Cable", "DSL", "T1", "T3 or faster"};

wxString lineName(int type)
{
    static constexpr const char *names[] = {"Unknown", "14.4K", "28.8K", "33.6K", "56K", "64K ISDN", "128K ISDN", "Cable", "DSL", "T1", "T3+"};
    return type >= 0 && type <= 10 ? wxGetTranslation(wxString::FromUTF8(names[type])) : wxString{};
}

int lineInk(int type) { return type >= 7 ? SpeedFast : type >= 5 ? SpeedMedium : SpeedSlow; }
