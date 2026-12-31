# Panel themes

The developer panel (Alt+X) has six themes. Choose one under **Profiles, Panel appearance, Theme**; it
applies at once and is kept for the next start.

| Theme | Name in settings | Look |
| --- | --- | --- |
| OpenRemix | `openremix` | grey with a blue accent; the default |
| Remix Plus | `remixplus` | plum, rose and cream, outlined fields, after Remix Plus's menu |
| Graphite | `graphite` | near black and neutral, teal accent |
| Light | `light` | dark text on white |
| High contrast | `contrast` | white and yellow on black, everything outlined |
| Ember | `ember` | warm browns, amber accent |

## Own colors

**Background** and **Accent** lie on top of the theme. **Use the theme's colors** takes them away again.
Choosing another theme starts with that theme's colors. On every theme but OpenRemix, text, fields and
lists turn dark or light with the background you pick, so that they can still be read. On OpenRemix your
colors apply as they always did; the panel says so when text gets hard to read.

## Which theme shows

1. The one chosen in the panel. It is in `openremix/state.conf` with the panel's other state:
   `panel.theme` (`auto`: none chosen), `panel.background` and `panel.accent` (`theme`: the theme's own,
   else `#rrggbb`).
2. With **Automatic** in the panel, the setting `rtx.native.ui.theme`. A game or a mod can bring its own
   theme with it, in a profile (`rtx.native.ui.theme = light`) or through `SetConfigVariable` or
   `remixapi_SetConfigDefaultEXT`. Capitals do not matter. Empty by default.
3. OpenRemix.

A name that no theme has is written to the log once and passed over. A `state.conf` from before there were
themes keeps its look: the old default colors are the OpenRemix theme, and colors you had picked stay on
it, whatever the game asks for.

## Adding a theme

Themes are data in `src/native/ui/themes.cpp`: a `Theme` has a name, a `Palette` (every color ImGui and
the panel's widgets draw with) and `Metrics` (rounding, borders, spacing, and how solid the notices over
the game are). Write a function like `ember()`: `complete()` fills a palette from about 25 colors, the
lines after it change single ones. Add it to the list in `themes()`; the panel, the setting and the tests
take it from there. Code that draws takes its colors from `ui::theme::colors()`, never a number of its own.

- `remix-ui-theme-test` checks that a theme leaves nothing out, that text has a contrast of 4.5 to 1 on
  everything it is drawn on (3 to 1 for dimmed and disabled text), and that the default theme is the look
  from before themes. A few pairs of that look are lower; the test lists them.
- `remix-ui-theme-pictures FOLDER [THEME...]` draws the panel in each theme to PNG files, without a
  window or a GPU.

What a game's plugin draws in its own tab uses the theme too, except for colors the plugin sets itself.

A theme costs nothing per frame: it is applied when it changes, and a comparison of the choices is all
that happens otherwise.
