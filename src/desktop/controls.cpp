#include "controls.h"

#include <wx/log.h>
#include <wx/clipbrd.h>
#include <wx/dcbuffer.h>
#include <wx/dcclient.h>
#include <wx/dcmemory.h>
#include <wx/dcscreen.h>
#include <wx/menu.h>
#include <wx/time.h>

#include <algorithm>
#include <sstream>

#if defined(IRONMX_GTK3_STYLE) && defined(__WXGTK__)
#include <gtk/gtk.h>
#endif

namespace {

void solidScrollbars(wxWindow &window)
{
#if defined(IRONMX_GTK3_STYLE) && defined(__WXGTK__)
    auto *widget = static_cast<GtkWidget *>(window.GetHandle());
    if (GTK_IS_SCROLLED_WINDOW(widget))
        gtk_scrolled_window_set_overlay_scrolling(GTK_SCROLLED_WINDOW(widget), FALSE);
#else
    (void)window;
#endif
}

void drawRuns(wxDC &dc, const std::vector<Run> &runs, int x, int y, int width, const wxColour &background)
{
    for (const auto &run : runs) {
        const auto extent = dc.GetTextExtent(run.text).x;
        dc.SetTextForeground(inkOn(run.colour, background));
        dc.DrawText(extent > width ? fitText(dc, run.text, width) : run.text, x, y);
        x += extent;
        width -= extent;
        if (width <= 0)
            return;
    }
}

} // namespace

void drawBevel(wxDC &dc, const wxRect &area, bool sunken)
{
    const auto light = ink(Chrome).ChangeLightness(170), dark = ink(Chrome).ChangeLightness(55);
    const int right = area.x + area.width - 1, bottom = area.y + area.height - 1;
    dc.SetPen(wxPen(sunken ? dark : light));
    dc.DrawLine(area.x, area.y, right, area.y);
    dc.DrawLine(area.x, area.y, area.x, bottom);
    dc.SetPen(wxPen(sunken ? light : dark));
    dc.DrawLine(area.x, bottom, right + 1, bottom);
    dc.DrawLine(right, area.y, right, bottom + 1);
}

wxString fitText(wxDC &dc, const wxString &text, int width)
{
    if (width <= 0)
        return {};
    if (dc.GetTextExtent(text).x <= width)
        return text;
    wxArrayInt extents;
    // Only as much as could fit. Hostile names can be very long.
    const auto part = text.Left(static_cast<std::size_t>(width));
    dc.GetPartialTextExtents(part, extents);
    const int dots = dc.GetTextExtent("...").x;
    std::size_t keep = 0;
    while (keep < extents.size() && extents[keep] + dots <= width)
        ++keep;
    return part.Left(keep) + "...";
}

int naturalCompare(const wxString &leftRaw, const wxString &rightRaw)
{
    const auto left = leftRaw.Lower(), right = rightRaw.Lower();
    auto a = left.begin(), b = right.begin();
    while (a != left.end() && b != right.end()) {
        if (wxIsdigit(*a) && wxIsdigit(*b)) {
            while (a != left.end() && *a == '0') ++a;
            while (b != right.end() && *b == '0') ++b;
            auto x = a, y = b;
            int first = 0;
            while (x != left.end() && y != right.end() && wxIsdigit(*x) && wxIsdigit(*y)) {
                if (!first && *x != *y)
                    first = *x < *y ? -1 : 1;
                ++x;
                ++y;
            }
            const bool more = x != left.end() && wxIsdigit(*x), less = y != right.end() && wxIsdigit(*y);
            if (more != less)
                return more ? 1 : -1;
            if (first)
                return first;
            a = x;
            b = y;
        } else {
            if (*a != *b)
                return *a < *b ? -1 : 1;
            ++a;
            ++b;
        }
    }
    return a == left.end() ? (b == right.end() ? 0 : -1) : 1;
}

void copyToClipboard(const wxString &text)
{
    if (text.empty() || !wxTheClipboard->Open())
        return;
    wxTheClipboard->SetData(new wxTextDataObject(text));
    wxTheClipboard->Close();
}

std::vector<Run> chatText(std::string_view raw, int initial)
{
    std::vector<Run> result;
    for (const auto &run : ironmx::chatRuns(raw))
        result.push_back({display(run.text), run.colour < 0 ? initial : ChatCode + run.colour});
    return result;
}

// ---- Buttons

ClassicButton::ClassicButton(wxWindow *parent, const wxString &label, std::function<void()> next, Glyph image)
    : action(std::move(next)), icon(image)
{
    SetBackgroundStyle(wxBG_STYLE_PAINT);
    Create(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxBORDER_NONE | wxWANTS_CHARS);
    wxControl::SetLabel(label);
    SetName(label);
    SetFont(classicFont());
    Bind(wxEVT_PAINT, &ClassicButton::paint, this);
    Bind(wxEVT_LEFT_DOWN, [this](wxMouseEvent &) { held = inside = true; if (!HasCapture()) CaptureMouse(); Refresh(); });
    Bind(wxEVT_LEFT_DCLICK, [this](wxMouseEvent &) { held = inside = true; if (!HasCapture()) CaptureMouse(); Refresh(); });
    Bind(wxEVT_MOTION, [this](wxMouseEvent &event) {
        const bool now = GetClientRect().Contains(event.GetPosition());
        if (held && now != inside) { inside = now; Refresh(); }
    });
    Bind(wxEVT_LEFT_UP, [this](wxMouseEvent &) {
        const bool run = held && inside;
        held = false;
        if (HasCapture()) ReleaseMouse();
        Refresh();
        if (run) trigger();
    });
    Bind(wxEVT_MOUSE_CAPTURE_LOST, [this](wxMouseCaptureLostEvent &) { held = false; Refresh(); });
    Bind(wxEVT_KEY_DOWN, [this](wxKeyEvent &event) {
        const auto code = event.GetKeyCode();
        if (code == WXK_SPACE || code == WXK_RETURN || code == WXK_NUMPAD_ENTER)
            trigger();
        else if (code == WXK_TAB)
            Navigate(event.ShiftDown() ? wxNavigationKeyEvent::IsBackward : wxNavigationKeyEvent::IsForward);
        else if (code == WXK_RIGHT || code == WXK_DOWN)
            Navigate(wxNavigationKeyEvent::IsForward);
        else if (code == WXK_LEFT || code == WXK_UP)
            Navigate(wxNavigationKeyEvent::IsBackward);
        else
            event.Skip();
    });
    for (const auto &type : {wxEVT_SET_FOCUS, wxEVT_KILL_FOCUS})
        Bind(type, [this](wxFocusEvent &event) { Refresh(); event.Skip(); });
}

void ClassicButton::trigger()
{
    if (IsEnabled() && action) {
        const auto run = action; // The action may replace or delete this button.
        run();
    }
}

void ClassicButton::popup(wxMenu &menu) { PopupMenu(&menu, 0, GetClientSize().y); }

void ClassicButton::setActive(bool value)
{
    if (value != pressed) { pressed = value; Refresh(); }
}

void ClassicButton::setWidth(int width) { characters = width; InvalidateBestSize(); }

void ClassicButton::SetLabel(const wxString &label)
{
    if (label == GetLabel())
        return;
    wxControl::SetLabel(label);
    SetName(label);
    Refresh();
}

bool ClassicButton::Enable(bool enable)
{
    const auto result = wxControl::Enable(enable);
    if (result) Refresh();
    return result;
}

wxSize ClassicButton::DoGetBestSize() const
{
    wxScreenDC dc;
    dc.SetFont(GetFont());
    const auto text = characters ? characters * dc.GetCharWidth() : dc.GetTextExtent(GetLabel()).x + FromDIP(14);
    return {text + (icon == Glyph::None ? 0 : FromDIP(20)), dc.GetCharHeight() + FromDIP(8)};
}

void ClassicButton::paint(wxPaintEvent &)
{
    wxAutoBufferedPaintDC dc(this);
    const auto area = GetClientRect();
    const bool down = pressed || (held && inside);
    const auto face = pressed ? wxColour(*wxWHITE) : ink(Chrome);
    dc.SetBackground(wxBrush(face));
    dc.Clear();
    drawBevel(dc, area, down);
    dc.SetFont(GetFont());
    dc.SetTextForeground(!IsEnabled() ? ink(Chrome).ChangeLightness(55) : pressed ? *wxBLACK : ink(ChromeInk));
    const auto size = dc.GetTextExtent(GetLabel());
    int x = (area.width - size.x) / 2;
    const int shift = down ? 1 : 0;
    if (icon != Glyph::None) {
        const auto image = FromDIP(16);
        dc.DrawBitmap(glyph(icon), FromDIP(4) + shift, (area.height - image) / 2 + shift, true);
        x = FromDIP(23);
    }
    const auto text = fitText(dc, GetLabel(), area.width - std::max(x, 3) - 3);
    dc.DrawText(text, std::max(x, 3) + shift, (area.height - size.y) / 2 + shift);
    if (HasFocus() && !held) {
        dc.SetPen(wxPen(ink(ChromeInk), 1, wxPENSTYLE_DOT));
        dc.SetBrush(*wxTRANSPARENT_BRUSH);
        dc.DrawRectangle(wxRect(area).Deflate(3));
    }
}

VerticalButton::VerticalButton(wxWindow *parent, const wxString &label, std::function<void()> action)
    : ClassicButton(parent, {}, std::move(action)), text(label)
{
    SetName(label);
    SetToolTip(label);
    Bind(wxEVT_PAINT, [this](wxPaintEvent &) {
        wxAutoBufferedPaintDC dc(this);
        dc.SetBackground(wxBrush(ink(Chrome)));
        dc.Clear();
        drawBevel(dc, GetClientRect(), false);
        dc.SetFont(GetFont());
        dc.SetTextForeground(ink(ChromeInk));
        const auto size = dc.GetTextExtent(text);
        dc.DrawRotatedText(text, (GetClientSize().x - size.y) / 2, (GetClientSize().y + size.x) / 2, 90);
    });
}

wxSize VerticalButton::DoGetBestSize() const
{
    wxScreenDC dc;
    dc.SetFont(GetFont());
    return {dc.GetCharHeight() + 4, dc.GetTextExtent(text).x + 6};
}

// ---- Tabs

TabStrip::TabStrip(wxWindow *parent)
{
    SetBackgroundStyle(wxBG_STYLE_PAINT);
    Create(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxBORDER_NONE | wxWANTS_CHARS);
    Bind(wxEVT_PAINT, &TabStrip::paint, this);
    Bind(wxEVT_SIZE, [this](wxSizeEvent &event) { arrange(); event.Skip(); });
    Bind(wxEVT_LEFT_DOWN, [this](wxMouseEvent &event) {
        if (auto *tab = hit(event.GetPosition())) select(std::string(tab->key));
    });
    Bind(wxEVT_MIDDLE_UP, [this](wxMouseEvent &event) {
        if (auto *tab = hit(event.GetPosition()); tab && onClose) onClose(std::string(tab->key));
    });
    Bind(wxEVT_CONTEXT_MENU, [this](wxContextMenuEvent &event) {
        const auto point = event.GetPosition();
        if (auto *tab = point == wxDefaultPosition ? nullptr : hit(ScreenToClient(point)); tab && onMenu)
            onMenu(std::string(tab->key));
    });
}

void TabStrip::arrange()
{
    const int height = classicFont().GetPixelSize().y + FromDIP(12), wide = GetClientSize().x;
    if (wide <= 0)
        return;
    const int across = std::max(1, wide / FromDIP(172)), width = std::min(FromDIP(172), wide);
    int index = 0;
    for (auto &tab : tabs) {
        tab.area = wxRect(index % across * width, index / across * height, width - 1, height - 1);
        ++index;
    }
    const int wanted = std::max(1, (index + across - 1) / across) * height;
    if (GetMinSize().y != wanted) {
        SetMinSize(wxSize(-1, wanted));
        CallAfter([this] { if (GetParent()) GetParent()->Layout(); });
    }
    Refresh();
}

TabStrip::Tab *TabStrip::hit(const wxPoint &point)
{
    for (auto &tab : tabs)
        if (tab.area.Contains(point))
            return &tab;
    return nullptr;
}

void TabStrip::add(const std::string &key, const wxString &title, Glyph icon, bool choose)
{
    if (!contains(key))
        tabs.push_back({key, title, icon, false, {}});
    arrange();
    if (choose || current.empty())
        select(key);
}

bool TabStrip::contains(const std::string &key) const
{
    return std::any_of(tabs.begin(), tabs.end(), [&](const Tab &tab) { return tab.key == key; });
}

std::vector<std::string> TabStrip::keys() const
{
    std::vector<std::string> result;
    for (const auto &tab : tabs) result.push_back(tab.key);
    return result;
}

void TabStrip::remove(const std::string &key)
{
    const auto found = std::find_if(tabs.begin(), tabs.end(), [&](const Tab &tab) { return tab.key == key; });
    if (found == tabs.end())
        return;
    const auto index = static_cast<std::size_t>(found - tabs.begin());
    const bool was = current == key;
    tabs.erase(found);
    arrange();
    if (was) {
        current.clear();
        if (!tabs.empty())
            select(std::string(tabs[std::min(index, tabs.size() - 1)].key));
    }
}

void TabStrip::setTitle(const std::string &key, const wxString &title)
{
    for (auto &tab : tabs)
        if (tab.key == key && tab.title != title) { tab.title = title; Refresh(); }
}

void TabStrip::setAttention(const std::string &key, bool value)
{
    for (auto &tab : tabs)
        if (tab.key == key && tab.attention != value) { tab.attention = value; Refresh(); }
}

void TabStrip::select(const std::string &key)
{
    if (!contains(key))
        return;
    current = key;
    setAttention(key, false);
    Refresh();
    if (onSelect)
        onSelect(current);
}

void TabStrip::step(int direction)
{
    for (std::size_t i = 0; i < tabs.size(); ++i)
        if (tabs[i].key == current) {
            select(std::string(tabs[(i + tabs.size() + static_cast<std::size_t>(direction + static_cast<int>(tabs.size()))) % tabs.size()].key));
            return;
        }
}

void TabStrip::paint(wxPaintEvent &)
{
    wxAutoBufferedPaintDC dc(this);
    dc.SetBackground(wxBrush(ink(Chrome)));
    dc.Clear();
    for (const auto &tab : tabs) {
        const bool open = tab.key == current;
        dc.SetPen(*wxTRANSPARENT_PEN);
        dc.SetBrush(wxBrush(open ? wxColour(*wxWHITE) : ink(Chrome)));
        dc.DrawRectangle(tab.area);
        drawBevel(dc, tab.area, open);
        dc.DrawBitmap(glyph(tab.icon), tab.area.x + FromDIP(4), tab.area.y + (tab.area.height - FromDIP(16)) / 2, true);
        dc.SetFont(classicFont(tab.attention));
        dc.SetTextForeground(tab.attention ? wxColour("#C00000") : open ? wxColour(*wxBLACK) : ink(ChromeInk));
        const auto text = fitText(dc, tab.title, tab.area.width - FromDIP(28));
        dc.DrawText(text, tab.area.x + FromDIP(23), tab.area.y + (tab.area.height - dc.GetCharHeight()) / 2);
    }
}

// ---- Lists

bool Cell::operator==(const Cell &other) const
{
    if (text != other.text || ink != other.ink || icon != other.icon || runs.size() != other.runs.size() ||
        std::abs(progress - other.progress) > 0.0005 || std::isnan(order) != std::isnan(other.order) ||
        (!std::isnan(order) && order != other.order))
        return false;
    for (std::size_t i = 0; i < runs.size(); ++i)
        if (runs[i].text != other.runs[i].text || runs[i].colour != other.runs[i].colour)
            return false;
    return true;
}

ClassicList::ClassicList(wxWindow *parent, const wxString &name, std::vector<Column> list) : columns(std::move(list))
{
    SetBackgroundStyle(wxBG_STYLE_PAINT);
    Create(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxVSCROLL | wxHSCROLL | wxBORDER_SUNKEN | wxWANTS_CHARS);
    solidScrollbars(*this);
    SetName(name);
    SetFont(classicFont());
    SetMinSize(FromDIP(wxSize(80, 50)));
    for (auto &column : columns)
        column.width = FromDIP(column.width);
    Bind(wxEVT_PAINT, &ClassicList::paint, this);
    later.Bind(wxEVT_TIMER, [this](wxTimerEvent &) { scheduled = false; flush(); });
    Bind(wxEVT_SIZE, [this](wxSizeEvent &event) { bars(); Refresh(); event.Skip(); });
    for (const auto &type : {wxEVT_LEFT_DOWN, wxEVT_LEFT_UP, wxEVT_LEFT_DCLICK, wxEVT_RIGHT_DOWN, wxEVT_MOTION, wxEVT_MOUSEWHEEL})
        Bind(type, &ClassicList::mouse, this);
    Bind(wxEVT_MOUSE_CAPTURE_LOST, [this](wxMouseCaptureLostEvent &) { resizing = pressedColumn = -1; Refresh(); });
    Bind(wxEVT_KEY_DOWN, &ClassicList::key, this);
    for (const auto &type : {wxEVT_SCROLLWIN_TOP, wxEVT_SCROLLWIN_BOTTOM, wxEVT_SCROLLWIN_LINEUP, wxEVT_SCROLLWIN_LINEDOWN,
                             wxEVT_SCROLLWIN_PAGEUP, wxEVT_SCROLLWIN_PAGEDOWN, wxEVT_SCROLLWIN_THUMBTRACK, wxEVT_SCROLLWIN_THUMBRELEASE})
        Bind(type, &ClassicList::scroll, this);
    for (const auto &type : {wxEVT_SET_FOCUS, wxEVT_KILL_FOCUS})
        Bind(type, [this](wxFocusEvent &event) { Refresh(); event.Skip(); });
    Bind(wxEVT_CONTEXT_MENU, [this](wxContextMenuEvent &event) {
        flush();
        if (event.GetPosition() != wxDefaultPosition && ScreenToClient(event.GetPosition()).y < headerHeight())
            return;
        if (onMenu)
            onMenu();
    });
}

int ClassicList::rowHeight() const { return GetFont().GetPixelSize().y + FromDIP(3); }
int ClassicList::headerHeight() const { return header ? GetFont().GetPixelSize().y + FromDIP(8) : 0; }
int ClassicList::pageRows() const { return std::max(1, (GetClientSize().y - headerHeight()) / std::max(1, rowHeight())); }

int ClassicList::totalWidth() const
{
    int width = 0;
    for (const auto &column : columns)
        width += column.width;
    return width;
}

void ClassicList::touch(bool sort)
{
    stale = true;
    unsorted = unsorted || sort;
    if (!scheduled && cost > 20) {
        scheduled = true;
        later.StartOnce(std::min(cost * 5, 2000)); // A long list must not keep the window busy while it grows.
    } else if (!scheduled) {
        scheduled = true;
        CallAfter([this] { scheduled = false; flush(); });
    }
}

int ClassicList::compare(const Node &a, const Node &b) const
{
    if (a.heading || b.heading)
        return a.serial < b.serial ? -1 : 1;
    if (priority)
        if (const int first = priority(a.key, b.key))
            return first;
    if (sorting >= 0) {
        static const Cell empty;
        const auto column = static_cast<std::size_t>(sorting);
        const auto &left = column < a.cells.size() ? a.cells[column] : empty;
        const auto &right = column < b.cells.size() ? b.cells[column] : empty;
        const bool x = !std::isnan(left.order), y = !std::isnan(right.order);
        int result = 0;
        if (x && y)
            result = left.order < right.order ? -1 : left.order > right.order ? 1 : 0;
        else if (x != y)
            return x ? -1 : 1; // Rows without a value stay last either way.
        else
            result = naturalCompare(left.text, right.text);
        if (result)
            return forward ? result : -result;
    }
    return a.serial < b.serial ? -1 : a.serial > b.serial ? 1 : 0;
}

void ClassicList::sortNodes(std::vector<Node *> &list)
{
    std::stable_sort(list.begin(), list.end(), [this](const Node *a, const Node *b) { return compare(*a, *b) < 0; });
    for (auto *node : list)
        if (!node->children.empty())
            sortNodes(node->children);
}

void ClassicList::flush()
{
    if (!stale)
        return;
    stale = false;
    const wxStopWatch watch;
    if (std::exchange(unsorted, false))
        sortNodes(roots);
    visible.clear();
    const std::function<void(const std::vector<Node *> &)> walk = [&](const std::vector<Node *> &list) {
        for (auto *node : list) {
            visible.push_back(node);
            if (node->open)
                walk(node->children);
        }
    };
    walk(roots);
    cost = static_cast<int>(watch.Time());
    bars();
    Refresh();
}

void ClassicList::bars()
{
    const int rows = static_cast<int>(visible.size()), page = pageRows();
    top = std::clamp(top, 0, std::max(0, rows - page));
    const int wide = totalWidth(), view = GetClientSize().x;
    left = std::clamp(left, 0, std::max(0, wide - view));
    SetScrollbar(wxVERTICAL, top, page, rows);
    SetScrollbar(wxHORIZONTAL, left, view, wide > view ? wide : 0);
}

void ClassicList::set(const std::string &key, std::vector<Cell> next, int rowInk, const std::string &parent)
{
    auto &slot = nodes[key];
    if (!slot) {
        slot = std::make_unique<Node>();
        slot->key = key;
        slot->serial = ++serial;
        auto *node = slot.get();
        const auto owner = parent.empty() ? nodes.end() : nodes.find(parent);
        node->parent = owner == nodes.end() || owner->second.get() == node ? nullptr : owner->second.get();
        (node->parent ? node->parent->children : roots).push_back(node);
        node->cells = std::move(next);
        node->ink = rowInk;
        touch(sorting >= 0 || priority);
        return;
    }
    auto *node = slot.get();
    if ((node->parent ? node->parent->key : std::string{}) != parent && (parent.empty() || nodes.count(parent))) {
        const bool chosen = node->chosen;
        erase(node);
        set(key, std::move(next), rowInk, parent);
        nodes[key]->chosen = chosen;
        return;
    }
    if (node->ink == rowInk && node->cells == next)
        return;
    bool order = false;
    if (sorting >= 0) {
        const auto column = static_cast<std::size_t>(sorting);
        order = column < next.size() && (column >= node->cells.size() || !(node->cells[column] == next[column]));
    }
    node->cells = std::move(next);
    node->ink = rowInk;
    if (order || priority)
        touch(true);
    else
        Refresh(); // GTK merges repeated requests into one repaint.
}

void ClassicList::setHeading(const std::string &key, const wxString &text, int colour)
{
    set(key, {Cell(text)}, colour);
    nodes[key]->heading = true;
}

void ClassicList::erase(Node *node)
{
    while (!node->children.empty())
        erase(node->children.back());
    auto &list = node->parent ? node->parent->children : roots;
    list.erase(std::remove(list.begin(), list.end(), node), list.end());
    visible.erase(std::remove(visible.begin(), visible.end(), node), visible.end());
    nodes.erase(std::string(node->key));
}

void ClassicList::remove(const std::string &key)
{
    const auto found = nodes.find(key);
    if (found == nodes.end())
        return;
    const bool chosen = found->second->chosen;
    erase(found->second.get());
    touch(false);
    if (chosen)
        changed();
}

void ClassicList::eraseAll(const std::unordered_set<Node *> &gone)
{
    if (gone.empty())
        return;
    const auto out = [&](Node *node) { return gone.count(node) || (node->parent && gone.count(node->parent)); };
    const auto drop = [&](std::vector<Node *> &list) { list.erase(std::remove_if(list.begin(), list.end(), out), list.end()); };
    std::vector<std::string> keys;
    std::unordered_set<Node *> parents;
    bool chosen = false;
    for (const auto &[key, node] : nodes) {
        if (!out(node.get())) {
            continue;
        }
        keys.push_back(key);
        chosen = chosen || node->chosen;
        if (node->parent && !gone.count(node->parent))
            parents.insert(node->parent);
    }
    drop(visible);
    drop(roots);
    for (auto *parent : parents)
        drop(parent->children);
    for (const auto &key : keys)
        nodes.erase(key);
    touch(false);
    if (chosen)
        changed();
}

void ClassicList::retain(const std::unordered_set<std::string> &keep)
{
    std::unordered_set<Node *> gone;
    for (const auto &[key, node] : nodes)
        if (!keep.count(key))
            gone.insert(node.get());
    eraseAll(gone);
}

void ClassicList::removeChildren(const std::string &key)
{
    if (const auto found = nodes.find(key); found != nodes.end())
        eraseAll({found->second->children.begin(), found->second->children.end()});
}

void ClassicList::setMore(const std::string &key, bool more)
{
    if (const auto found = nodes.find(key); found != nodes.end() && found->second->more != more) {
        found->second->more = more;
        Refresh();
    }
}

void ClassicList::clear()
{
    if (nodes.empty())
        return;
    visible.clear();
    roots.clear();
    nodes.clear();
    top = left = 0;
    touch(false);
    changed();
}

const std::vector<Cell> *ClassicList::cells(const std::string &key) const
{
    const auto found = nodes.find(key);
    return found == nodes.end() ? nullptr : &found->second->cells;
}

std::string ClassicList::parentOf(const std::string &key) const
{
    const auto found = nodes.find(key);
    return found == nodes.end() || !found->second->parent ? std::string{} : found->second->parent->key;
}

std::vector<std::string> ClassicList::childrenOf(const std::string &key) const
{
    std::vector<std::string> result;
    if (const auto found = nodes.find(key); found != nodes.end())
        for (const auto *child : found->second->children)
            result.push_back(child->key);
    return result;
}

std::vector<std::string> ClassicList::keys() const
{
    std::vector<std::string> result;
    for (const auto *node : roots)
        result.push_back(node->key);
    return result;
}

std::vector<std::string> ClassicList::selection() const
{
    std::vector<std::string> result;
    const_cast<ClassicList *>(this)->flush();
    for (const auto *node : visible)
        if (node->chosen)
            result.push_back(node->key);
    return result;
}

int ClassicList::indexOf(const std::string &key)
{
    flush();
    for (std::size_t i = 0; i < visible.size(); ++i)
        if (visible[i]->key == key)
            return static_cast<int>(i);
    return -1;
}

void ClassicList::reveal(int index)
{
    if (index < 0)
        return;
    const int page = pageRows();
    if (index < top)
        top = index;
    else if (index >= top + page)
        top = index - page + 1;
    bars();
}

void ClassicList::select(const std::string &key, bool show)
{
    const auto index = indexOf(key);
    if (index < 0)
        return;
    moveTo(index, false, false);
    if (show)
        reveal(index);
}

void ClassicList::selectAll()
{
    flush();
    for (auto *node : visible)
        node->chosen = !node->heading;
    Refresh();
    changed();
}

void ClassicList::changed()
{
    if (onSelect && !updating) {
        updating = true;
        onSelect();
        updating = false;
    }
}

void ClassicList::expand(const std::string &key, bool open)
{
    const auto found = nodes.find(key);
    if (found == nodes.end() || found->second->open == open)
        return;
    if (open && onExpand)
        onExpand(key, true);
    found->second->open = open;
    if (!open) // Hidden rows cannot stay selected.
        for (auto *child : found->second->children)
            child->chosen = false;
    if (!open && onExpand)
        onExpand(key, false);
    touch(false);
}

void ClassicList::toggle(const std::string &key)
{
    if (const auto found = nodes.find(key); found != nodes.end() && found->second->foldable())
        expand(key, !found->second->open);
}

void ClassicList::sortBy(int column, bool ascending)
{
    sorting = column;
    forward = ascending;
    touch(true);
}

void ClassicList::remember(ironmx::Settings &settings, const char *key)
{
    store = &settings;
    storeKey = key;
    std::istringstream saved(settings.desktopLayout(key));
    int value = 0;
    if (!(saved >> value) || value != static_cast<int>(columns.size()))
        return; // Saved for a different set of columns.
    for (auto &column : columns)
        if (saved >> value && value >= 16 && value <= 3000)
            column.width = value;
    int direction = 0;
    if (saved >> value >> direction && value >= -1 && value < static_cast<int>(columns.size()))
        sortBy(value, direction != 0);
}

void ClassicList::save()
{
    if (!store)
        return;
    std::ostringstream text;
    text << columns.size();
    for (const auto &column : columns)
        text << ' ' << column.width;
    text << ' ' << sorting << ' ' << forward;
    try { store->setDesktopLayout(storeKey, text.str()); }
    catch (const std::exception &error) { wxLogDebug("%s", error.what()); }
}

wxString ClassicList::copyText() const
{
    wxString text;
    for (const auto &key : selection()) {
        const auto &row = *cells(key);
        if (!text.empty())
            text += "\n";
        for (std::size_t i = 0; i < row.size(); ++i)
            text += (i ? "\t" : "") + row[i].text;
    }
    return text;
}

ClassicList::Node *ClassicList::at(const wxPoint &point, int *index)
{
    flush();
    if (point.y < headerHeight())
        return nullptr;
    const int row = top + (point.y - headerHeight()) / rowHeight();
    if (row < 0 || row >= static_cast<int>(visible.size()))
        return nullptr;
    if (index)
        *index = row;
    return visible[static_cast<std::size_t>(row)];
}

int ClassicList::dividerAt(const wxPoint &point) const
{
    if (!header || point.y >= headerHeight())
        return -1;
    int x = -left;
    for (std::size_t i = 0; i < columns.size(); ++i) {
        x += columns[i].width;
        if (std::abs(point.x - x) <= FromDIP(4))
            return static_cast<int>(i);
    }
    return -1;
}

int ClassicList::columnAt(int position) const
{
    int x = -left;
    for (std::size_t i = 0; i < columns.size(); ++i) {
        x += columns[i].width;
        if (position < x)
            return static_cast<int>(i);
    }
    return -1;
}

void ClassicList::moveTo(int index, bool extend, bool keep)
{
    if (visible.empty())
        return;
    index = std::clamp(index, 0, static_cast<int>(visible.size()) - 1);
    auto *node = visible[static_cast<std::size_t>(index)];
    if (extend) {
        int from = indexOf(anchor);
        if (from < 0)
            from = index;
        for (int i = 0; i < static_cast<int>(visible.size()); ++i) {
            const bool within = i >= std::min(from, index) && i <= std::max(from, index);
            auto *item = visible[static_cast<std::size_t>(i)];
            item->chosen = !item->heading && (within || (keep && item->chosen));
        }
    } else {
        if (!keep)
            for (auto *item : visible)
                item->chosen = false;
        if (!node->heading)
            node->chosen = true;
        anchor = node->key;
    }
    focus = node->key;
    Refresh();
    changed();
}

void ClassicList::mouse(wxMouseEvent &event)
{
    const auto point = event.GetPosition();
    const auto type = event.GetEventType();
    if (type == wxEVT_MOUSEWHEEL) {
        if (event.GetWheelAxis() == wxMOUSE_WHEEL_HORIZONTAL) {
            left += event.GetWheelRotation() * FromDIP(30) / std::max(1, event.GetWheelDelta());
        } else {
            top -= event.GetWheelRotation() * 3 / std::max(1, event.GetWheelDelta());
        }
        bars();
        Refresh();
        return;
    }
    if (type == wxEVT_MOTION) {
        if (resizing >= 0) {
            columns[static_cast<std::size_t>(resizing)].width = std::max(FromDIP(16), resizeWidth + point.x - resizeStart);
            bars();
            Refresh();
            return;
        }
        SetCursor(dividerAt(point) >= 0 ? wxCursor(wxCURSOR_SIZEWE) : wxNullCursor);
        // The full text of a shortened cell.
        wxString tip;
        if (auto *node = at(point); node && !node->heading) {
            const int column = columnAt(point.x);
            if (column >= 0 && column < static_cast<int>(node->cells.size())) {
                const auto &cell = node->cells[static_cast<std::size_t>(column)];
                if (GetTextExtent(cell.text.Left(400)).x > columns[static_cast<std::size_t>(column)].width - FromDIP(8))
                    tip = cell.text.Left(1000);
            }
        }
        if (tip != GetToolTipText())
            tip.empty() ? UnsetToolTip() : SetToolTip(tip);
        return;
    }
    if (type == wxEVT_LEFT_UP) {
        if (HasCapture())
            ReleaseMouse();
        if (std::exchange(resizing, -1) >= 0) {
            save();
        } else if (const int column = std::exchange(pressedColumn, -1); column >= 0) {
            if (point.y < headerHeight() && columnAt(point.x) == column) {
                if (onHeader) {
                    onHeader(column);
                } else {
                    sortBy(column, column == sorting ? !forward : true);
                    save();
                    if (onSorted)
                        onSorted();
                }
            }
        }
        Refresh();
        return;
    }
    SetFocus();
    if (type == wxEVT_RIGHT_DOWN)
        event.Skip(); // GTK sends the context menu event only after this.
    if (point.y < headerHeight()) {
        if (type == wxEVT_RIGHT_DOWN)
            return;
        if (const int divider = dividerAt(point); divider >= 0) {
            if (type == wxEVT_LEFT_DCLICK) { // Fit to the widest visible text.
                int width = GetTextExtent(columns[static_cast<std::size_t>(divider)].title).x;
                for (const auto *node : visible)
                    if (!node->heading && divider < static_cast<int>(node->cells.size()))
                        width = std::max(width, GetTextExtent(node->cells[static_cast<std::size_t>(divider)].text.Left(300)).x +
                                                    (divider || flat ? 0 : FromDIP(node->parent ? 40 : 20)));
                columns[static_cast<std::size_t>(divider)].width = width + FromDIP(12);
                bars();
                save();
                Refresh();
                return;
            }
            resizing = divider;
            resizeStart = point.x;
            resizeWidth = columns[static_cast<std::size_t>(divider)].width;
        } else {
            pressedColumn = columnAt(point.x);
        }
        if (!HasCapture())
            CaptureMouse();
        Refresh();
        return;
    }
    int index = -1;
    auto *node = at(point, &index);
    if (!node) {
        if (type == wxEVT_LEFT_DOWN && !event.ControlDown() && !event.ShiftDown()) {
            for (auto *item : visible)
                item->chosen = false;
            Refresh();
            changed();
        }
        return;
    }
    const int box = point.x + left;
    if (type != wxEVT_RIGHT_DOWN && !flat && !node->parent && node->foldable() && box < FromDIP(18)) {
        toggle(node->key);
        return;
    }
    if (type == wxEVT_LEFT_DCLICK) {
        if (onActivate && !node->heading)
            onActivate(std::string(node->key));
        return;
    }
    if (type == wxEVT_RIGHT_DOWN) {
        if (!node->chosen)
            moveTo(index, false, false);
        return; // The context menu event follows.
    }
    if (event.ControlDown() && !event.ShiftDown()) {
        node->chosen = !node->chosen && !node->heading;
        focus = anchor = node->key;
        Refresh();
        changed();
    } else {
        moveTo(index, event.ShiftDown(), event.ControlDown());
    }
}

void ClassicList::key(wxKeyEvent &event)
{
    flush();
    int index = std::max(0, indexOf(focus));
    const int last = static_cast<int>(visible.size()) - 1;
    const auto go = [&](int next) {
        next = std::clamp(next, 0, std::max(0, last));
        moveTo(next, event.ShiftDown(), event.ControlDown());
        reveal(next);
    };
    const auto code = event.GetKeyCode();
    if (event.ControlDown() && code == 'A') { selectAll(); return; }
    if (event.ControlDown() && (code == 'C' || code == WXK_INSERT)) { copyToClipboard(copyText()); return; }
    if (event.AltDown() || (event.ControlDown() && code > 32 && code < 127)) { event.Skip(); return; }
    switch (code) {
    case WXK_UP: go(index - 1); return;
    case WXK_DOWN: go(indexOf(focus) < 0 ? 0 : index + 1); return;
    case WXK_PAGEUP: go(index - pageRows()); return;
    case WXK_PAGEDOWN: go(index + pageRows()); return;
    case WXK_HOME: go(0); return;
    case WXK_END: go(last); return;
    case WXK_LEFT: case WXK_RIGHT: case WXK_NUMPAD_ADD: case WXK_NUMPAD_SUBTRACT: {
        auto *node = nodes.count(focus) ? nodes[focus].get() : nullptr;
        const bool open = code == WXK_RIGHT || code == WXK_NUMPAD_ADD;
        if (node && node->foldable() && node->open != open)
            expand(focus, open);
        else if (node && node->parent && code == WXK_LEFT)
            select(std::string(node->parent->key));
        else {
            left += code == WXK_LEFT ? -FromDIP(40) : code == WXK_RIGHT ? FromDIP(40) : 0;
            bars();
            Refresh();
        }
        return;
    }
    case WXK_RETURN: case WXK_NUMPAD_ENTER:
        if (onActivate && nodes.count(focus) && nodes[focus]->chosen)
            onActivate(std::string(focus));
        return;
    case WXK_TAB:
        Navigate(event.ShiftDown() ? wxNavigationKeyEvent::IsBackward : wxNavigationKeyEvent::IsForward);
        return;
    case WXK_WINDOWS_MENU: case WXK_MENU:
        if (onMenu) onMenu();
        return;
    case WXK_F10:
        if (event.ShiftDown() && onMenu) { onMenu(); return; }
        break;
    default: break;
    }
    const auto character = event.GetUnicodeKey();
    if (character != WXK_NONE && character >= 32 && !visible.empty()) {
        const auto now = wxGetLocalTimeMillis().GetValue();
        if (now - typedAt > 1000)
            typed.clear();
        typedAt = now;
        typed += wxString(character).Lower().utf8_string();
        const auto wanted = wxString::FromUTF8(typed);
        for (int step = typed.size() > 1 ? 0 : 1; step <= last + 1; ++step) {
            const int next = (index + step) % (last + 1);
            const auto *node = visible[static_cast<std::size_t>(next)];
            if (!node->cells.empty() && node->cells[0].text.Lower().StartsWith(wanted)) { go(next); return; }
        }
        return;
    }
    event.Skip();
}

void ClassicList::scroll(wxScrollWinEvent &event)
{
    const auto type = event.GetEventType();
    const bool vertical = event.GetOrientation() == wxVERTICAL;
    int &value = vertical ? top : left;
    const int step = vertical ? 1 : FromDIP(20), page = vertical ? pageRows() : GetClientSize().x;
    if (type == wxEVT_SCROLLWIN_TOP) value = 0;
    else if (type == wxEVT_SCROLLWIN_BOTTOM) value = std::numeric_limits<int>::max() / 2;
    else if (type == wxEVT_SCROLLWIN_LINEUP) value -= step;
    else if (type == wxEVT_SCROLLWIN_LINEDOWN) value += step;
    else if (type == wxEVT_SCROLLWIN_PAGEUP) value -= page;
    else if (type == wxEVT_SCROLLWIN_PAGEDOWN) value += page;
    else value = event.GetPosition();
    bars();
    Refresh();
}

void ClassicList::paint(wxPaintEvent &)
{
    wxAutoBufferedPaintDC dc(this);
    const auto background = ink(Surface);
    dc.SetBackground(wxBrush(background));
    dc.Clear();
    dc.SetFont(GetFont());
    const int height = rowHeight(), first = headerHeight(), pad = FromDIP(4), wide = GetClientSize().x;
    const int lift = (height - dc.GetCharHeight()) / 2;
    for (int row = 0; row <= pageRows(); ++row) {
        const auto index = static_cast<std::size_t>(top + row);
        if (index >= visible.size())
            break;
        const auto &node = *visible[index];
        const int y = first + row * height;
        if (node.heading) {
            const auto &text = node.cells.front().text;
            const auto size = dc.GetTextExtent(text);
            const int x = (wide - size.x) / 2;
            dc.SetPen(wxPen(inkOn(node.ink, background)));
            dc.DrawLine(pad, y + height / 2, x - pad, y + height / 2);
            dc.DrawLine(x + size.x + pad, y + height / 2, wide - pad, y + height / 2);
            dc.SetTextForeground(inkOn(node.ink, background));
            dc.DrawText(text, x, y + lift);
            continue;
        }
        const auto behind = node.chosen ? ink(Selected) : background;
        if (node.chosen) {
            dc.SetPen(*wxTRANSPARENT_PEN);
            dc.SetBrush(wxBrush(behind));
            dc.DrawRectangle(0, y, wide, height);
        }
        int x = -left;
        for (std::size_t c = 0; c < columns.size(); x += columns[c].width, ++c) {
            if (x > wide || x + columns[c].width < 0 || c >= node.cells.size())
                continue;
            const auto &cell = node.cells[c];
            int start = x + pad, room = columns[c].width - 2 * pad;
            if (!c && !flat) {
                const int indent = FromDIP(node.parent ? 34 : 18);
                if (node.foldable()) {
                    const int side = FromDIP(8), by = y + (height - side) / 2, bx = x + pad;
                    dc.SetPen(wxPen(inkOn(TreeButton, behind)));
                    dc.SetBrush(*wxTRANSPARENT_BRUSH);
                    dc.DrawRectangle(bx, by, side + 1, side + 1);
                    dc.DrawLine(bx + 2, by + side / 2, bx + side - 1, by + side / 2);
                    if (!node.open)
                        dc.DrawLine(bx + side / 2, by + 2, bx + side / 2, by + side - 1);
                }
                start = x + indent;
                room = columns[c].width - indent - pad;
            }
            if (cell.icon != Glyph::None) {
                dc.DrawBitmap(glyph(cell.icon), start, y + (height - FromDIP(16)) / 2, true);
                start += FromDIP(20);
                room -= FromDIP(20);
            }
            if (room <= 0)
                continue;
            if (cell.progress >= 0) {
                const wxRect bar(start, y + 1, room, height - 2);
                dc.SetPen(wxPen(inkOn(Progress, behind)));
                dc.SetBrush(wxBrush(background));
                dc.DrawRectangle(bar);
                dc.SetPen(*wxTRANSPARENT_PEN);
                dc.SetBrush(wxBrush(ink(Progress)));
                const int done = static_cast<int>(std::lround((bar.width - 4) * std::clamp(cell.progress, 0.0, 1.0)));
                if (done > 0)
                    dc.DrawRectangle(bar.x + 2, bar.y + 2, done, bar.height - 4);
                const auto size = dc.GetTextExtent(cell.text);
                dc.SetTextForeground(inkOn(Text, background));
                dc.DrawText(fitText(dc, cell.text, bar.width - 4), bar.x + std::max(2, (bar.width - size.x) / 2), y + lift);
                continue;
            }
            if (!cell.runs.empty()) {
                wxDCClipper clip(dc, start, y, room, height);
                drawRuns(dc, cell.runs, start, y + lift, room, behind);
                continue;
            }
            const auto role = cell.ink >= 0 ? cell.ink : node.ink;
            dc.SetTextForeground(node.chosen && role == Text ? ink(SelectedText) : inkOn(role, behind));
            const auto text = fitText(dc, cell.text.length() > 600 ? cell.text.Left(600) : cell.text, room);
            dc.DrawText(text, columns[c].right ? start + room - dc.GetTextExtent(text).x : start, y + lift);
        }
        if (HasFocus() && node.key == focus) {
            dc.SetPen(wxPen(inkOn(Text, behind), 1, wxPENSTYLE_DOT));
            dc.SetBrush(*wxTRANSPARENT_BRUSH);
            dc.DrawRectangle(0, y, wide, height);
        }
    }
    if (!header)
        return;
    int x = -left;
    for (std::size_t c = 0; c <= columns.size(); ++c) {
        const bool rest = c == columns.size();
        const int width = rest ? std::max(0, wide - x) : columns[c].width;
        if (width <= 0)
            break;
        const wxRect area(x, 0, width, first);
        const bool down = !rest && pressedColumn == static_cast<int>(c);
        dc.SetPen(*wxTRANSPARENT_PEN);
        dc.SetBrush(wxBrush(ink(Chrome)));
        dc.DrawRectangle(area);
        drawBevel(dc, area, down);
        if (!rest) {
            dc.SetTextForeground(ink(ChromeInk));
            const int arrow = sorting == static_cast<int>(c) ? FromDIP(11) : 0;
            const auto title = fitText(dc, columns[c].title, width - 2 * pad - arrow);
            const int size = dc.GetTextExtent(title).x, y = (first - dc.GetCharHeight()) / 2;
            const int at = columns[c].right ? x + width - pad - size - arrow : x + pad;
            dc.DrawText(title, at, y);
            if (arrow) {
                const int ax = at + size + FromDIP(4), ay = first / 2;
                dc.SetBrush(wxBrush(ink(Chrome).ChangeLightness(55)));
                wxPoint up[] = {{ax, ay + 2}, {ax + 6, ay + 2}, {ax + 3, ay - 2}}, dn[] = {{ax, ay - 2}, {ax + 6, ay - 2}, {ax + 3, ay + 2}};
                dc.DrawPolygon(3, forward ? up : dn);
            }
        }
        x += width;
    }
}

// ---- Chat text

ChatView::ChatView(wxWindow *parent, const wxString &name)
{
    SetBackgroundStyle(wxBG_STYLE_PAINT);
    Create(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxVSCROLL | wxBORDER_SUNKEN | wxWANTS_CHARS);
    solidScrollbars(*this);
    SetName(name);
    SetFont(classicFont());
    SetCursor(wxCURSOR_IBEAM);
    Bind(wxEVT_PAINT, &ChatView::paint, this);
    Bind(wxEVT_SIZE, [this](wxSizeEvent &event) { arrange(); Refresh(); event.Skip(); });
    Bind(wxEVT_MOUSEWHEEL, [this](wxMouseEvent &event) {
        scrollTo(top - event.GetWheelRotation() * 3 / std::max(1, event.GetWheelDelta()));
    });
    const auto scrolled = [this](wxScrollWinEvent &event) {
        const auto type = event.GetEventType();
        const int page = std::max(1, GetClientSize().y / rowHeight());
        scrollTo(type == wxEVT_SCROLLWIN_TOP ? 0 : type == wxEVT_SCROLLWIN_BOTTOM ? total() :
                 type == wxEVT_SCROLLWIN_LINEUP ? top - 1 : type == wxEVT_SCROLLWIN_LINEDOWN ? top + 1 :
                 type == wxEVT_SCROLLWIN_PAGEUP ? top - page : type == wxEVT_SCROLLWIN_PAGEDOWN ? top + page : event.GetPosition());
    };
    for (const auto &type : {wxEVT_SCROLLWIN_TOP, wxEVT_SCROLLWIN_BOTTOM, wxEVT_SCROLLWIN_LINEUP, wxEVT_SCROLLWIN_LINEDOWN,
                             wxEVT_SCROLLWIN_PAGEUP, wxEVT_SCROLLWIN_PAGEDOWN, wxEVT_SCROLLWIN_THUMBTRACK, wxEVT_SCROLLWIN_THUMBRELEASE})
        Bind(type, scrolled);
    Bind(wxEVT_LEFT_DOWN, [this](wxMouseEvent &event) {
        SetFocus();
        from = to = lines.empty() ? std::nullopt : std::optional<Spot>(spotAt(event.GetPosition()));
        dragging = true;
        if (!HasCapture()) CaptureMouse();
        Refresh();
    });
    Bind(wxEVT_MOTION, [this](wxMouseEvent &event) {
        if (!dragging || !from || lines.empty()) return;
        if (event.GetY() < 0) scrollTo(top - 1);
        else if (event.GetY() > GetClientSize().y) scrollTo(top + 1);
        to = spotAt(event.GetPosition());
        Refresh();
    });
    Bind(wxEVT_LEFT_UP, [this](wxMouseEvent &) { dragging = false; if (HasCapture()) ReleaseMouse(); });
    Bind(wxEVT_MOUSE_CAPTURE_LOST, [this](wxMouseCaptureLostEvent &) { dragging = false; });
    Bind(wxEVT_KEY_DOWN, [this](wxKeyEvent &event) {
        const int page = std::max(1, GetClientSize().y / rowHeight());
        const auto code = event.GetKeyCode();
        if (event.ControlDown() && (code == 'C' || code == WXK_INSERT)) copy();
        else if (event.ControlDown() && code == 'A') {
            if (!lines.empty()) { from = Spot{}; to = Spot{lines.size() - 1, lines.back().text.length()}; Refresh(); }
        } else if (code == WXK_PAGEUP) scrollTo(top - page);
        else if (code == WXK_PAGEDOWN) scrollTo(top + page);
        else if (code == WXK_UP) scrollTo(top - 1);
        else if (code == WXK_DOWN) scrollTo(top + 1);
        else if (code == WXK_HOME) scrollTo(0);
        else if (code == WXK_END) scrollTo(total());
        else if (code == WXK_TAB)
            Navigate(event.ShiftDown() ? wxNavigationKeyEvent::IsBackward : wxNavigationKeyEvent::IsForward);
        else event.Skip();
    });
    Bind(wxEVT_CONTEXT_MENU, [this](wxContextMenuEvent &) { if (onMenu) onMenu(); });
}

int ChatView::rowHeight() const { return std::max(1, GetFont().GetPixelSize().y + FromDIP(3)); }

int ChatView::total() const
{
    int rows = 0;
    for (const auto &line : lines)
        rows += static_cast<int>(std::max<std::size_t>(1, line.starts.size()));
    return rows;
}

void ChatView::append(std::vector<Run> runs)
{
    // One line per newline. Very long text from a server is cut, not refused.
    std::vector<Line> fresh(1);
    std::size_t length = 0;
    for (auto &run : runs) {
        run.text.Replace("\r\n", "\n");
        run.text.Replace("\r", "\n");
        run.text.Replace("\t", "    ");
        if (length + run.text.length() > 8192)
            run.text = run.text.Left(8192 - length);
        length += run.text.length();
        std::size_t begin = 0;
        while (true) {
            const auto end = run.text.find('\n', begin);
            const auto part = run.text.substr(begin, end == wxString::npos ? wxString::npos : end - begin);
            if (!part.empty()) {
                fresh.back().runs.push_back({part, run.colour});
                fresh.back().text += part;
            }
            if (end == wxString::npos)
                break;
            fresh.emplace_back();
            begin = end + 1;
        }
    }
    for (auto &line : fresh)
        lines.push_back(std::move(line));
    std::size_t removed = 0;
    int rows = 0;
    while (lines.size() > maximum) {
        rows += static_cast<int>(std::max<std::size_t>(1, lines.front().starts.size()));
        lines.pop_front();
        ++removed;
    }
    if (removed) {
        for (auto *spot : {&from, &to})
            if (*spot) {
                if ((*spot)->line < removed) { from.reset(); to.reset(); break; }
                (*spot)->line -= removed;
            }
        if (!pinned)
            top = std::max(0, top - rows);
    }
    if (!scheduled) {
        scheduled = true;
        CallAfter([this] { scheduled = false; arrange(); Refresh(); });
    }
}

void ChatView::clear()
{
    lines.clear();
    from.reset();
    to.reset();
    top = 0;
    pinned = true;
    arrange();
    Refresh();
}

void ChatView::setLimit(std::size_t count)
{
    maximum = std::clamp<std::size_t>(count, 50, 5000);
    while (lines.size() > maximum)
        lines.pop_front();
    from.reset();
    to.reset();
    arrange();
    Refresh();
}

void ChatView::wrap(Line &line, int width, wxDC &dc)
{
    line.width = width;
    line.starts.assign(1, 0);
    const auto &text = line.text;
    if (text.empty())
        return;
    wxArrayInt extents;
    dc.GetPartialTextExtents(text, extents);
    const auto length = std::min<std::size_t>(text.length(), extents.size());
    std::size_t start = 0, space = 0;
    int base = 0;
    const int indent = FromDIP(8);
    for (std::size_t i = 0; i < length; ++i) {
        const int limit = width - (line.starts.size() > 1 ? indent : 0);
        if (extents[i] - base > limit && i > start) {
            const auto next = space > start ? space : i;
            line.starts.push_back(next);
            start = next;
            base = next ? extents[next - 1] : 0;
            space = 0;
        }
        if (text[i] == ' ')
            space = i + 1;
    }
}

void ChatView::arrange()
{
    const int width = std::max(40, GetClientSize().x - FromDIP(8));
    wxClientDC dc(this);
    dc.SetFont(GetFont());
    for (auto &line : lines)
        if (line.width != width)
            wrap(line, width, dc);
    const int rows = total(), page = std::max(1, GetClientSize().y / rowHeight());
    if (pinned)
        top = std::max(0, rows - page);
    top = std::clamp(top, 0, std::max(0, rows - page));
    SetScrollbar(wxVERTICAL, top, page, rows);
}

void ChatView::scrollTo(int row)
{
    const int rows = total(), page = std::max(1, GetClientSize().y / rowHeight());
    top = std::clamp(row, 0, std::max(0, rows - page));
    pinned = top >= rows - page;
    SetScrollbar(wxVERTICAL, top, page, rows);
    Refresh();
}

ChatView::Spot ChatView::spotAt(const wxPoint &point)
{
    int row = top + std::max(0, point.y) / rowHeight();
    for (std::size_t i = 0; i < lines.size(); ++i) {
        const auto &line = lines[i];
        const int count = static_cast<int>(std::max<std::size_t>(1, line.starts.size()));
        if (row >= count) {
            row -= count;
            continue;
        }
        const auto index = static_cast<std::size_t>(row);
        const auto begin = line.starts.empty() ? 0 : line.starts[index];
        const auto end = index + 1 < line.starts.size() ? line.starts[index + 1] : line.text.length();
        wxClientDC dc(this);
        dc.SetFont(GetFont());
        wxArrayInt extents;
        dc.GetPartialTextExtents(line.text.substr(begin, end - begin), extents);
        const int x = point.x - FromDIP(4) - (index ? FromDIP(8) : 0);
        std::size_t at = 0;
        while (at < extents.size() && (extents[at] + (at ? extents[at - 1] : 0)) / 2 < x)
            ++at;
        return {i, begin + at};
    }
    return {lines.size() - 1, lines.back().text.length()};
}

wxString ChatView::selectedText() const
{
    if (!from || !to || (!(*from < *to) && !(*to < *from)))
        return {};
    const auto a = std::min(*from, *to), b = std::max(*from, *to);
    wxString result;
    for (auto i = a.line; i <= b.line && i < lines.size(); ++i) {
        const auto &text = lines[i].text;
        const auto begin = i == a.line ? a.at : 0, end = i == b.line ? b.at : text.length();
        if (i != a.line)
            result += "\n";
        if (begin < text.length())
            result += text.substr(begin, end > begin ? end - begin : 0);
    }
    return result;
}

wxString ChatView::text() const
{
    wxString result;
    for (const auto &line : lines)
        result += line.text + "\n";
    return result;
}

void ChatView::copy() const { copyToClipboard(selectedText()); }

void ChatView::paint(wxPaintEvent &)
{
    wxAutoBufferedPaintDC dc(this);
    const auto background = ink(Surface);
    dc.SetBackground(wxBrush(background));
    dc.Clear();
    dc.SetFont(GetFont());
    const int height = rowHeight(), pad = FromDIP(4), rows = GetClientSize().y / height + 1;
    const bool chosen = from && to && (*from < *to || *to < *from);
    const auto a = chosen ? std::min(*from, *to) : Spot{}, b = chosen ? std::max(*from, *to) : Spot{};
    int row = -top;
    for (std::size_t i = 0; i < lines.size() && row < rows; ++i) {
        const auto &line = lines[i];
        const int count = static_cast<int>(std::max<std::size_t>(1, line.starts.size()));
        if (row + count <= 0) {
            row += count;
            continue;
        }
        for (int part = 0; part < count; ++part, ++row) {
            if (row < 0 || row >= rows)
                continue;
            const auto begin = line.starts.empty() ? 0 : line.starts[static_cast<std::size_t>(part)];
            const auto end = part + 1 < count ? line.starts[static_cast<std::size_t>(part) + 1] : line.text.length();
            int x = pad + (part ? FromDIP(8) : 0);
            std::size_t offset = 0;
            for (const auto &run : line.runs) {
                const auto runEnd = offset + run.text.length();
                auto at = std::max(begin, offset);
                const auto stop = std::min(end, runEnd);
                while (at < stop) {
                    // Split again where the selection starts or ends.
                    auto until = stop;
                    const Spot here{i, at};
                    const bool marked = chosen && !(here < a) && here < b;
                    if (chosen && here < a && a.line == i && a.at < until) until = a.at;
                    if (marked && b.line == i && b.at < until) until = b.at;
                    const auto text = run.text.substr(at - offset, until - at);
                    const auto size = dc.GetTextExtent(text);
                    const auto behind = marked ? ink(Selected) : background;
                    if (marked) {
                        dc.SetPen(*wxTRANSPARENT_PEN);
                        dc.SetBrush(wxBrush(behind));
                        dc.DrawRectangle(x, row * height, size.x, height);
                    }
                    dc.SetTextForeground(inkOn(run.colour, behind));
                    dc.DrawText(text, x, row * height + (height - size.y) / 2);
                    x += size.x;
                    at = until;
                }
                offset = runEnd;
                if (offset >= end)
                    break;
            }
        }
    }
}

// ---- Status light

Light::Light(wxWindow *parent)
{
    SetBackgroundStyle(wxBG_STYLE_PAINT);
    Create(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxBORDER_NONE);
    SetMinSize(FromDIP(wxSize(14, 46)));
    Bind(wxEVT_PAINT, [this](wxPaintEvent &) {
        wxAutoBufferedPaintDC dc(this);
        const auto area = GetClientRect();
        dc.SetBackground(*wxBLACK_BRUSH);
        dc.Clear();
        drawBevel(dc, area, true);
        dc.SetPen(*wxTRANSPARENT_PEN);
        dc.SetBrush(wxBrush(state == Ready ? wxColour("#00E000") : wxColour("#003800")));
        const int third = area.height / 3;
        dc.DrawRectangle(3, 2 * third + 1, area.width - 6, third - 4);
        dc.SetBrush(wxBrush(state == Working ? wxColour("#F0E000") : wxColour("#383400")));
        dc.DrawRectangle(3, third + 1, area.width - 6, third - 3);
        dc.SetBrush(wxBrush(state == Off ? wxColour("#E00000") : wxColour("#380000")));
        dc.DrawRectangle(3, 3, area.width - 6, third - 4);
    });
}

void Light::set(State next)
{
    if (state != next) { state = next; Refresh(); }
}
