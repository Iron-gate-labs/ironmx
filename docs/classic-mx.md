# Classic MX interface

The desktop follows WinMX 3.53.
lists what each part was taken from. Reference screenshots are not in the
source or in the package. The icons are original.

There is one layout. **Settings, Appearance** loads the standard dark or light
colours, edits single colours, sets the text size, and saves or loads a colour
file. Keys: Ctrl+1 to Ctrl+7 open the pages, Ctrl+T a new search, Ctrl+W closes
a tab, Ctrl+Tab goes to the next one.

## Differences from 3.53

| Difference | Reason |
| --- | --- |
| The name, icons and help text are IronMX's own | They belong to somebody else |
| The window title bar belongs to the Linux desktop | It is drawn by the window manager |
| Primary connection is experimental, with low limits; it asks before each connection and can be chosen only when the ports allow it | The original primary protocol was never published. IronMX follows a later published specification ([origin](primary-provenance.md)) |
| Hosted channels can be joined from this computer only | Listing one needs a primary connection |
| The UDP page has a port, but no test | A secondary connection does not use UDP |
| The TCP page can open the port on the router, and Networks has three lines about it | 3.53 left that to the user |
| Topic blue is lighter on black | The original is hard to read |
| A warning before the first connection and the first channel | The networks have no encryption |
| Networks also has the server directory, WSX and address check | Kept from earlier IronMX versions |

## Colour file

A text file of at most 4096 bytes. The first line is `IRONMX-COLOURS-3`. Then
one `name #RRGGBB` line for each colour, and `font-size N`. Names that are left
out keep the Classic Dark value. The older forms 1 and 2 still load. WinMX `.clr` files do not.
