#pragma once

#include "theme.h"

#include <wx/control.h>
#include <wx/panel.h>
#include <wx/timer.h>

#include <cmath>
#include <deque>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// The classic controls are drawn by IronMX. They hold their own rows and
// selection, so no native list can be asked for a selection it does not have,
// and a changed cell repaints without rebuilding anything.

void drawBevel(wxDC &dc, const wxRect &area, bool sunken);

class ClassicButton : public wxControl {
public:
    ClassicButton(wxWindow *parent, const wxString &label, std::function<void()> action, Glyph icon = Glyph::None);
    void setAction(std::function<void()> next) { action = std::move(next); }
    void setActive(bool value);          // The open page or a switched-on option.
    bool active() const { return pressed; }
    void setWidth(int width);            // In characters of the current font, or 0 for natural size.
    void SetLabel(const wxString &label) override;
    void setIcon(Glyph next) { icon = next; Refresh(); }
    void popup(wxMenu &menu);
    bool Enable(bool enable = true) override;
    bool AcceptsFocusFromKeyboard() const override { return true; }

protected:
    wxSize DoGetBestSize() const override;

private:
    std::function<void()> action;
    Glyph icon;
    bool pressed = false, held = false, inside = false;
    int characters = 0;
    void paint(wxPaintEvent &);
    void trigger();
};

// The tall CLEAR button beside the search fields.
class VerticalButton : public ClassicButton {
public:
    VerticalButton(wxWindow *parent, const wxString &label, std::function<void()> action);
protected:
    wxSize DoGetBestSize() const override;
private:
    wxString text;
};

// Rows of page buttons, as under Chat and Search.
class TabStrip : public wxPanel {
public:
    explicit TabStrip(wxWindow *parent);
    std::function<void(const std::string &)> onSelect;
    std::function<void(const std::string &)> onMenu, onClose;
    void add(const std::string &key, const wxString &title, Glyph icon, bool select = true);
    void remove(const std::string &key);
    void setTitle(const std::string &key, const wxString &title);
    void setAttention(const std::string &key, bool value);
    void select(const std::string &key);   // Also calls onSelect.
    bool contains(const std::string &key) const;
    const std::string &selected() const { return current; }
    std::vector<std::string> keys() const;
    void step(int direction);

private:
    struct Tab { std::string key; wxString title; Glyph icon; bool attention = false; wxRect area; };
    std::vector<Tab> tabs;
    std::string current;
    int rows = 1;
    void arrange();
    void paint(wxPaintEvent &);
    Tab *hit(const wxPoint &point);
};

struct Run {
    wxString text;
    int colour = Text;
};

struct Cell {
    Cell() = default;
    Cell(const char *value) : text(wxString::FromUTF8(value)) {}
    Cell(wxString value, int colour = -1, double sort = std::numeric_limits<double>::quiet_NaN())
        : text(std::move(value)), ink(colour), order(sort) {}
    Cell(std::vector<Run> parts) : runs(std::move(parts)) { for (const auto &part : runs) text += part.text; }
    wxString text;
    int ink = -1;          // -1 uses the row colour.
    double order = std::numeric_limits<double>::quiet_NaN(); // Number to sort by, when it is one.
    double progress = -1;  // 0 to 1 draws a bar with a percentage.
    std::vector<Run> runs; // Several colours in one cell.
    Glyph icon = Glyph::None;
    bool operator==(const Cell &other) const;
};

struct Column {
    wxString title;
    int width = 100;
    bool right = false;
};

class ClassicList : public wxWindow {
public:
    ClassicList(wxWindow *parent, const wxString &name, std::vector<Column> columns);

    std::function<void(const std::string &)> onActivate;
    std::function<void()> onMenu;       // The clicked row is already selected.
    std::function<void()> onSelect;
    std::function<void(int)> onHeader;  // Replaces sorting when set.
    std::function<void()> onSorted;     // The user chose another order.
    std::function<void(const std::string &, bool open)> onExpand; // Before it opens, and after it closed.

    // Adds or changes one row. Rows keep their identity, selection and expansion.
    void set(const std::string &key, std::vector<Cell> cells, int rowInk = Text, const std::string &parent = {});
    void setHeading(const std::string &key, const wxString &text, int colour); // A centred divider.
    void remove(const std::string &key);
    void removeChildren(const std::string &key);
    void setMore(const std::string &key, bool more); // It can be opened. onExpand adds the rows.
    bool isOpen(const std::string &key) const { const auto found = nodes.find(key); return found != nodes.end() && found->second->open; }
    void clear();
    bool contains(const std::string &key) const { return nodes.count(key) != 0; }
    const std::vector<Cell> *cells(const std::string &key) const;
    std::string parentOf(const std::string &key) const;
    std::vector<std::string> childrenOf(const std::string &key) const;
    std::vector<std::string> keys() const;     // Top level, in display order.
    void retain(const std::unordered_set<std::string> &keep);
    std::size_t count() const { return nodes.size(); }

    std::vector<std::string> selection() const; // In display order.
    void select(const std::string &key, bool reveal = true);
    void selectAll();
    void expand(const std::string &key, bool open);
    void toggle(const std::string &key);

    void sortBy(int column, bool ascending);
    int sortColumn() const { return sorting; }
    bool sortAscending() const { return forward; }
    void keepOrder() { sorting = -1; touch(true); }
    // An order that comes before the chosen column, such as available files first.
    std::function<int(const std::string &, const std::string &)> priority;
    void resort() { touch(true); }
    void setFlat(bool value) { flat = value; }  // No room for +/- boxes.
    void hideHeader() { header = false; }
    void remember(ironmx::Settings &settings, const char *key); // Column widths and order.
    wxString copyText() const;
    bool AcceptsFocus() const override { return IsEnabled(); }

private:
    struct Node {
        std::string key;
        Node *parent = nullptr;
        std::vector<Node *> children;
        std::vector<Cell> cells;
        int ink = Text;
        bool open = false, chosen = false, heading = false, more = false;
        bool foldable() const { return more || !children.empty(); }
        std::size_t serial = 0;
    };
    std::vector<Column> columns;
    std::unordered_map<std::string, std::unique_ptr<Node>> nodes;
    std::vector<Node *> roots;
    std::vector<Node *> visible;
    std::size_t serial = 0;
    std::string focus, anchor, typed;
    long long typedAt = 0;
    int sorting = -1;
    bool forward = true, flat = false, header = true;
    bool stale = false, unsorted = false, scheduled = false, updating = false;
    int cost = 0; // Milliseconds that the last sorting took.
    wxTimer later;
    int top = 0, left = 0, resizing = -1, resizeStart = 0, resizeWidth = 0, pressedColumn = -1;
    ironmx::Settings *store = nullptr;
    std::string storeKey;

    void touch(bool sort);
    void flush();
    void sortNodes(std::vector<Node *> &list);
    int compare(const Node &a, const Node &b) const;
    void erase(Node *node);
    void eraseAll(const std::unordered_set<Node *> &gone); // Quickly, also for very many.
    int rowHeight() const;
    int headerHeight() const;
    int pageRows() const;
    int totalWidth() const;
    void bars();
    void reveal(int index);
    int indexOf(const std::string &key);
    Node *at(const wxPoint &point, int *index = nullptr);
    int dividerAt(const wxPoint &point) const;
    int columnAt(int x) const;
    void moveTo(int index, bool extend, bool keep);
    void changed();
    void save();
    void paint(wxPaintEvent &);
    void mouse(wxMouseEvent &);
    void key(wxKeyEvent &);
    void scroll(wxScrollWinEvent &);
};

// A bounded, coloured transcript. Lines wrap, can be selected and copied.
class ChatView : public wxWindow {
public:
    ChatView(wxWindow *parent, const wxString &name);
    void append(std::vector<Run> runs);
    void clear();
    void setLimit(std::size_t lines);
    std::size_t limit() const { return maximum; }
    wxString selectedText() const;
    wxString text() const;
    void copy() const;
    std::function<void()> onMenu;
    bool AcceptsFocus() const override { return true; }

private:
    struct Line {
        std::vector<Run> runs;
        wxString text;
        std::vector<std::size_t> starts; // First character of each screen row.
        int width = -1;                  // The width these rows were made for.
    };
    struct Spot { std::size_t line = 0, at = 0; bool operator<(const Spot &o) const { return line != o.line ? line < o.line : at < o.at; } };
    std::deque<Line> lines;
    std::size_t maximum = 500;
    int top = 0;            // First visible screen row.
    bool pinned = true;     // Follow new text.
    bool dragging = false, scheduled = false;
    std::optional<Spot> from, to;
    int rowHeight() const;
    int total() const;
    void wrap(Line &line, int width, wxDC &dc);
    void arrange();
    Spot spotAt(const wxPoint &point);
    void paint(wxPaintEvent &);
    void scrollTo(int row);
};

// The status light on the Networks page.
class Light : public wxWindow {
public:
    explicit Light(wxWindow *parent);
    enum State { Off, Working, Ready };
    void set(State next);
private:
    State state = Off;
};

wxString fitText(wxDC &dc, const wxString &text, int width);
int naturalCompare(const wxString &left, const wxString &right);
void copyToClipboard(const wxString &text);
std::vector<Run> chatText(std::string_view raw, int initial);
