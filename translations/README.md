# IronMX language packs

IronMX loads the wxWidgets `ironmx` gettext domain for the current system
locale. Start with `ironmx.pot`, translate the messages into a `.po` file,
and compile the catalog with `msgfmt`. Put it at
`<catalog-root>/<locale>/LC_MESSAGES/ironmx.mo` and set `IRONMX_LOCALE_DIR`
to that catalog root when starting IronMX. wxWidgets falls back to the
English labels when a translation is missing.

The template covers workspace navigation, common action buttons, WPN private messaging, and alpha help.
Protocol strings, file identities and stored names use their original
values. Several protocol diagnostics and older dialog strings remain in English.
