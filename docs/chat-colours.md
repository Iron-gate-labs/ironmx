# WinMX chat colour codes

IronMX reads and shows the formatting that WinMX 3.53 rooms use. The only
documented formatting is colour. No bold, underline, font or background code
was found in any reference, so none is implemented.

## Forms

| Form | Where | Meaning |
| --- | --- | --- |
| byte `0x03`, then one index byte | Frames from a room server | Change colour until the next code |
| `#cN#`, N in decimal | Typed in names, messages, topics and server texts | The same index, written by hand |

The typed number is the wire index. The room-server chart prints 51 in
`0080FF`, and an independent client defines wire byte `0x33` (51) as the same
colour. WinMX 3.31 shows typed codes as text. 3.53 shows them as colours.

Text returns to the default colour at the end of each message. There is no
separate reset code. Room servers write index 1 to go back to normal text.

## Values

| Index | Use | RGB | Index | Use | RGB |
| --- | --- | --- | --- | --- | --- |
| 1 | Normal text | `FFFFFF` | 6 | Message of the day | `80FFFF` |
| 2 | User name | `FFFF00` | 7 | Topic | `0000FF` |
| 3 | Action | `FF00FF` | 8 | Server and operator | `FF0000` |
| 4 | Has entered | `80FF00` | 9 | Grey | `7F7F7F` |
| 5 | Has left | `FF8080` | | | |

48 to 75 in order: `7F7F7F FFFFFF 0000FF 0080FF 00FFFF 00FF80 00FF00 80FF00
FFFF00 FF8000 FF0000 FF0080 FF00FF 8000FF C0C0C0 404040 000080 004080 008080
008040 008000 408000 808000 804000 800000 800040 800080 400080`.

## Sources

1. WinMXWorld, WCS room-server guide, `/images/wcs_colours.png`. The colour of
   each printed number was sampled from the image: 1 to 9 and 51 to 75. This is
   the primary source. The same image says any number from 1 to 255 is accepted.
2. WinPy 0.1 `ChatTab.py` agrees with every sampled value from 51 to 75. It adds
   49 and 50. It differs at 2, which the chart, the second client and the
   screenshots all show as yellow.
3. wpn-purple 0.2.1 `color.c` agrees with the chart on 2 to 5, 7 and 8. Its table
   from 50 up has one extra black entry, so each later colour sits one place too
   high. The chart decides. It is the only source for 48.

These are facts read from the references. No source code was copied.

## Input that is not in the chart

- An index with no published value is removed and the colour does not change.
- A typed form that is not `#c`, one to three digits from 1 to 255, `#` stays as
  literal text.
- A `0x03` at the end of a string is dropped. Other control bytes become spaces.
- `#c?#`, a random colour in one room server, is that server's own shorthand. It
  stays literal.

## Display

Indexes 1 to 8 are roles: normal text, user name, action and so on. Each one
can be changed under Settings, Appearance, Change Colors. In Classic Dark they
start as the published values, except the topic, which starts as `5050FF`
because `0000FF` can hardly be read on black. Index 9 and 48 to 75 are fixed.

Every colour is moved towards black or white only as far as needed for a
contrast of 3 to 1 with its background, so yellow can be read on Classic Light.

## Rank in the user list

A 3.53 room server sends one rank byte with each user. wpnchatd 0.0.4 sends 1
for an operator, 2 for a user with voice and 0 for everybody else. WinMXWorld's
command guide says that operators show `@` and users with voice `+` before the
name. IronMX shows them that way.

## Text from a 3.53 client

A 3.53 client sends its text as frame `0x1450`: the string and its NUL. This is
what WinPy, wpn-purple and WinMXWorld's packet index have. wpnchatd closes the
connection of a 3.53 user who sends `0x00C8`, which IronMX 0.12 did. A 3.31
client sends `0x00C8` with one rank byte. IronMX rooms accept both.
