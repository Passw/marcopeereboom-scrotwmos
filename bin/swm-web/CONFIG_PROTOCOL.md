# Config WebSocket Protocol

Runtime configuration for scrotwmos web backend.  Config messages
use a separate `"config"` WebSocket protocol, keeping the `"control"`
protocol for the main UI.

## Connection

Connect to the same host/port as the control WebSocket, using
protocol name `"config"`:

```javascript
new WebSocket('ws://localhost:8080', 'config');
```

## Message Types

### Client -> Server

#### config_set

Set a single config value.  The server validates, applies immediately,
and responds with `config_ack` or `config_error`.

```json
{"type":"config_set","key":"border_width","value":"2"}
```

- `key` — config option name (see table below).
- `value` — string representation.  Booleans: `"0"` or `"1"`.
  Integers: decimal string.  Colors: CSS color or X11 `rgb:RR/GG/BB`.
  Floats: decimal with period (e.g. `"0.75"`).

#### config_dump

Request all current config values.  No payload fields.

```json
{"type":"config_dump"}
```

Server responds with a `config_dump` message containing all values.

#### config_reset

Reset all config values to spectrwm defaults.  No payload fields.

```json
{"type":"config_reset"}
```

Server resets values, sends `config` (legacy), then a fresh
`config_dump`, and recomputes layout.

### Server -> Client

#### config_dump (response)

All current config values as key-value pairs (all values are strings).

```json
{
  "type": "config_dump",
  "values": {
    "border_width": "1",
    "color_focus": "red",
    "color_unfocus": "#888888",
    "tile_gap": "0",
    "bar_enabled": "1",
    ...
  }
}
```

#### config_ack

Confirms a `config_set` was applied successfully.

```json
{"type":"config_ack","key":"border_width","value":"2"}
```

#### config_error

A `config_set` was rejected.

```json
{"type":"config_error","key":"focus_close","message":"focus_close: invalid value: top"}
```

## Supported Config Keys (75 total)

### Appearance (7 keys)

| Key                    | Type  | Default  | Range/Validation        |
|------------------------|-------|----------|-------------------------|
| border_width           | int   | 1        | 0 or more               |
| color_focus            | color | red      | CSS/X11 color           |
| color_unfocus          | color | #888888  | CSS/X11 color           |
| disable_border         | bool  | 0        | 0, 1 or always          |
| disable_border_always  | bool  | 0        | config_dump only        |
| disable_padding        | bool  | 0        | 0, 1 or always          |
| disable_padding_always | bool  | 0        | config_dump only        |

### Layout (10 keys)

| Key                    | Type   | Default | Range/Validation            |
|------------------------|--------|---------|-----------------------------|
| tile_gap               | int    | 0       | any integer                 |
| region_padding         | int    | 0       | 0 or more                   |
| maximize_hide_bar      | bool   | 0       | 0 or 1                      |
| maximize_hide_other    | bool   | 0       | 0 or 1                      |
| max_layout_maximize    | bool   | 1       | 0 or 1                      |
| fullscreen_hide_other  | bool   | 0       | 0 or 1                      |
| fullscreen_unfocus     | word   | none    | none, restore, iconify, float, below, quick_below |
| maximized_unfocus      | word   | restore | none, restore, iconify, float, below, quick_below |
| dialog_ratio           | float  | 0.60    | >0.3 and <=1.0              |
| spawn_position         | word   | last    | first, last, next, previous |

### Center Layout (4 keys)

| Key                    | Type  | Default | Validation |
|------------------------|-------|---------|------------|
| center_adaptive        | bool  | 0       | 0 or 1     |
| center_autobalance     | bool  | 0       | 0 or 1     |
| center_noautostack     | bool  | 0       | 0 or 1     |
| center_nowrap          | bool  | 0       | 0 or 1     |

### Status Bar (20 keys)

| Key                      | Type   | Default              | Range/Validation    |
|--------------------------|--------|----------------------|---------------------|
| bar_enabled              | bool   | 1                    | 0 or 1              |
| bar_at_bottom            | bool   | 0                    | 0 or 1              |
| bar_border_width         | int    | 1                    | 0 or more           |
| bar_justify              | word   | left                 | left, center, right |
| bar_padding_horizontal   | int    | 0                    | 0 or more           |
| bar_padding_vertical     | int    | 0                    | 0 or more           |
| bar_workspace_limit      | int    | 0                    | 0-100 (0=all)       |
| bar_color                | color  | black                | CSS/X11 color       |
| bar_font_color           | color  | #a0a0a0              | CSS/X11 color       |
| bar_border_color         | color  | #008080              | CSS/X11 color       |
| bar_format               | string | (empty)              | spectrwm format str |
| clock_enabled            | bool   | 1                    | 0 or 1              |
| clock_format             | string | %a %b %d %R %Z %Y   | strftime(3) format  |
| stack_enabled            | bool   | 1                    | 0 or 1              |
| iconic_enabled           | bool   | 0                    | 0 or 1              |
| urgent_enabled           | bool   | 0                    | 0 or 1              |
| urgent_collapse          | bool   | 0                    | 0 or 1              |
| window_class_enabled     | bool   | 1                    | 0 or 1              |
| window_instance_enabled  | bool   | 1                    | 0 or 1              |
| window_name_enabled      | bool   | 0                    | 0 or 1              |

### Focus (4 keys)

| Key              | Type | Default | Range/Validation                         |
|------------------|------|---------|------------------------------------------|
| focus_close      | word | previous | first, last, next, previous, prior |
| focus_close_wrap | bool | 1       | 0 or 1                                   |
| focus_default    | word | last    | last, first |
| uniconify_order  | word | workspace | workspace, earliest, latest |

### Workspaces (6 keys)

| Key                  | Type | Default | Range/Validation    |
|----------------------|------|---------|---------------------|
| workspace_limit      | int  | 10      | 1-100               |
| cycle_empty          | bool | 0       | 0 or 1              |
| cycle_visible        | bool | 0       | 0 or 1              |
| workspace_autorotate | bool | 0       | 0 or 1              |
| workspace_clamp      | bool | 0       | 0 or 1              |
| workspace_indicator  | int  | 8707    | SWM_WSI_* bitmask   |

### Mark Strings (23 keys)

All are string type.

| Key                                  | Default |
|--------------------------------------|---------|
| focus_mark_none                      | (empty) |
| focus_mark_normal                    | (empty) |
| focus_mark_floating                  | (f)     |
| focus_mark_free                      | (*)     |
| focus_mark_maximized                 | (m)     |
| workspace_mark_current               | *       |
| workspace_mark_current_suffix        | (empty) |
| workspace_mark_urgent                | !       |
| workspace_mark_urgent_suffix         | (empty) |
| workspace_mark_active                | ^       |
| workspace_mark_active_suffix         | (empty) |
| workspace_mark_empty                 | -       |
| workspace_mark_empty_suffix          | (empty) |
| stack_mark_vertical                  | [\|]    |
| stack_mark_vertical_flip             | [>]     |
| stack_mark_vertical_center           | (\|)    |
| stack_mark_vertical_center_flip      | (>)     |
| stack_mark_horizontal                | [-]     |
| stack_mark_horizontal_flip           | [v]     |
| stack_mark_horizontal_center         | (-)     |
| stack_mark_horizontal_center_flip    | (v)     |
| stack_mark_max                       | [ ]     |
| stack_mark_floating                  | [~]     |

### Web Backend (1 key)

| Key    | Type   | Default | Validation                |
|--------|--------|---------|---------------------------|
| modkey | string | Mod1    | Mod1, Mod4, or Control    |

### Keybind Customization

Keybinds use spectrwm's `bind[action] = MOD+Key` syntax:

```json
{"type":"config_set","key":"bind[focus_next]","value":"MOD+k"}
{"type":"config_set","key":"unbind","value":"MOD+j"}
```

- `bind[action_name]` — bind an action to a key combo.
  Uses spectrwm modifier names: `MOD` (configured modkey),
  `Shift`, `Control`, `Mod1`, `Mod4`.
  Key names: `Return`, `Tab`, `Delete`, `space`, `Left`, `Right`,
  `Up`, `Down`, `F1`-`F12`, single letters (`j`, `k`), digits, etc.
- `unbind` — remove the binding for a key combo.

Valid action names: `focus_next`, `focus_prev`, `focus_main`,
`cycle_layout`, `layout_vertical`, `layout_horizontal`,
`swap_main`, `swap_next`, `swap_prev`,
`master_grow`, `master_shrink`, `master_add`, `master_del`,
`float_toggle`, `fullscreen_toggle`, `maximize_toggle`,
`iconify`, `uniconify`, `bar_toggle`,
`wind_del` (close window), `quit`,
`ws_next`, `ws_prev`, `ws_prior`, `ws_1`-`ws_100`,
`mvws_1`-`mvws_100`.

#### Keybind Message (Server → Client)

On connect and after any bind/unbind change, the server sends the
full keybind table:

```json
{
  "type": "keybinds",
  "bindings": [
    {"code": "KeyJ", "mod": 8, "action": "focus_next"},
    {"code": "Enter", "mod": 9, "action": "spawn_term"},
    ...
  ]
}
```

- `code` — browser `KeyboardEvent.code` string
- `mod` — SWM_MOD_* bitmask (Shift=1, Control=4, Alt/Mod1=8, Super/Mod4=64)
- `action` — action name string: `close_win` for `wind_del`, and
  `ws_N`, `mvws_N` counted from 0

### Deprecated Aliases

| Alias               | Maps to                 |
|----------------------|-------------------------|
| title_class_enabled  | window_class_enabled    |
| title_name_enabled   | window_instance_enabled |

## Server Implementation Notes

### Validation

The server validates before applying:

1. **Key whitelist** — reject keys libswm's config does not know
   with `config_error`.
2. **Type checking** — an integer that does not parse (strtol)
   reads as 0.  A boolean is an integer: nonzero is on.  A word
   not in its key's list is rejected.  Colors are checked for
   injection characters (`"`, `\`, `<`, `>`, control characters)
   and are 63 bytes at most.
3. **Range checking** — a value out of the range in the validation
   column above is clamped to it; a `dialog_ratio` out of range
   reads as 0.60.
4. **String length** — a value is 255 bytes at most.

### Side Effects

After validation, the server:

1. Sets the corresponding C global variable.
2. Sets `layout_dirty = 1`.
3. Calls `send_bar()` to refresh.
4. Sends `config` (legacy) so index.html updates and the browser
   re-renders with new colors.
5. For `bind`, `unbind` and `modkey`: sends the keybind table.
6. Sends `config_ack` to the requesting client.

### Persistence

Config changes via WebSocket are runtime-only.  The server loads
`~/.scrotwmos.conf` at startup (simple `key = value` format).
WebSocket changes override until the process restarts.

### Config File Format

```
# ~/.scrotwmos.conf
modkey = Control
border_width = 2
tile_gap = 4
bind[focus_next] = MOD+n
bind[layout_vertical] = MOD+t
unbind = MOD+grave
```

Lines starting with `#` are comments.  Each line is `key = value`.
All 75 config keys and the bind/unbind syntax are supported.
