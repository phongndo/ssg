-- ssg.tile: window layouts, written in Lua on ssg's primitives. It ships
-- inside ssg; a config uses it with
--
--   local tile = require("ssg.tile")
--   tile.setup { layout = "stack", gap = 10, float = { "com.apple.systempreferences" } }
--
-- and binds the functions below to keys. Each Desktop, on each display, has
-- its own layout:
--
--   stack   every window fills the screen, or stays where you snapped it;
--           a window you drag goes back
--   bsp     each new window splits a tile in two, as in yabai: the focused
--           window's, if ssg still sees the one before focused, else the largest
--   scroll  an experimental strip of columns. Excess windows share an edge
--           column until you scroll to them. All windows stay on screen.
--
-- Windows you float (tile.float), and windows of apps listed in `float`, are
-- left where you put them. So are dialogs, panels, minimized windows, full
-- screen windows and the windows of hidden apps. In bsp, drop a window on
-- another to swap them, and drag a window's edge to resize its split.
--
-- Loading moves nothing: windows move when one opens or closes, when you
-- press a key, when you let go of a drag, or when the Dock releases space
-- it took from a tile. Layouts persist across `ssg reload` through store.set.
-- Restarting ssg starts afresh.

---@alias ssg.tile.Name "stack"|"bsp"|"scroll"
---@alias ssg.tile.Dir "left"|"right"|"up"|"down"

---@class ssg.tile.Single
---@field width? number fraction of the available width, default 1
---@field max_width? number cap in points
---@field center? boolean center the window horizontally, default true

---@class ssg.tile.Display
---@field layout? ssg.tile.Name
---@field single? ssg.tile.Single

---@class ssg.tile.Rule
---@field app? string bundle id
---@field subrole? string Accessibility subrole
---@field title? string Lua pattern
---@field mode "tile"|"float"|"ignore"

---@class ssg.tile.Options
---@field layout? ssg.tile.Name for Desktops you have not set
---@field gap? number points around and between windows
---@field float? string[] bundle ids whose windows always float
---@field snap_back? boolean in stack, a dragged window goes back
---@field drag_preview? boolean show swap targets in built-in BSP and scroll, default true
---@field step? number how much tile.grow changes a split
---@field single? ssg.tile.Single size of a lone tiled window
---@field displays? table<string, ssg.tile.Display> overrides by display UUID
---@field rules? ssg.tile.Rule[] first match wins
---@field columns? integer number of visible columns in scroll, default 2
---@field history? integer undo steps kept in memory, default 32, zero disables

---@class ssg.tile
local M = {}

local type = type
local pairs = pairs
local ipairs = ipairs
local tostring = tostring
local tonumber = tonumber
local floor = math.floor
local ceil = math.ceil
local abs = math.abs
local max = math.max
local min = math.min
local mtype = math.type
local sformat = string.format
local tconcat = table.concat
local tremove = table.remove
local tunpack = table.unpack

---@type ssg.tile.Options
local opts = {
  layout = "stack",   -- for Desktops you have not set
  gap = 10,           -- points around and between windows
  float = {},         -- bundle ids whose windows always float
  snap_back = true,   -- in stack, a dragged window goes back
  drag_preview = true,
  step = 0.05,        -- how much tile.grow changes a split
  columns = 2,
  history = 32,
}
local float_apps = {}
local known_screens -- nil until setup has registered the layout hooks

local STORE = "ssg.tile"
-- Kept across reloads:
--   spaces[key] = { layout = "bsp", order = { ids }, tree = bsp tree,
--                   zoomed = id }
--   floating[id] = true, unzoomed[id] = frame
local S = { spaces = {}, floating = {}, unzoomed = {} }

---@alias ssg.tile.Ids table<integer, ssg.Window> windows on screen, by id

---@class ssg.tile.Layout
---@field add fun(ws: table, id: integer, near: integer?, area: ssg.Rect)
---@field remove fun(ws: table, id: integer)
---@field arrange fun(ws: table, ids: ssg.tile.Ids, area: ssg.Rect): table<integer, ssg.Rect>
---@field swap fun(ws: table, a: integer, b: integer)
---@field grow fun(ws: table, id: integer, delta: number, ids: ssg.tile.Ids)
---@field resize fun(ws: table, id: integer, target: ssg.Rect, frame: ssg.Rect, area: ssg.Rect, ids: ssg.tile.Ids)

---@type table<string, ssg.tile.Layout>
local layouts = {}  -- by name; filled in below
local builtin_stack, builtin_stack_add, builtin_stack_remove, builtin_stack_arrange, builtin_stack_swap,
  builtin_stack_grow, builtin_stack_resize
local builtin_bsp, builtin_bsp_add, builtin_bsp_remove, builtin_bsp_arrange, builtin_bsp_swap, builtin_bsp_grow,
  builtin_bsp_resize
local custom_tree
local custom_ws

local function mark_custom_tree(ws)
  if not custom_tree then custom_tree = setmetatable({}, { __mode = "k" }) end
  custom_tree[ws] = true
end

local function mark_custom_ws(ws)
  if not custom_ws then custom_ws = setmetatable({}, { __mode = "k" }) end
  custom_ws[ws] = true
end

local function is_pure_bsp_tree(node)
  if type(node) ~= "table" then return false end
  local count = 0
  for _ in pairs(node) do count = count + 1 end
  if node.id ~= nil then
    if mtype(node.id) ~= "integer" then return false end
    if count == 1 then return true end
    local tabs = node.tabs
    if count ~= 2 or type(tabs) ~= "table" or #tabs < 2 or tabs[1] ~= node.id then return false end
    for i = 1, #tabs do if mtype(tabs[i]) ~= "integer" then return false end end
    return true
  end
  return count == 4 and (node.dir == "h" or node.dir == "v") and type(node.ratio) == "number"
    and is_pure_bsp_tree(node.a) and is_pure_bsp_tree(node.b)
end

local function builtin_bsp_intact()
  local cur = layouts.bsp
  return cur == builtin_bsp and cur.add == builtin_bsp_add and cur.remove == builtin_bsp_remove
    and cur.arrange == builtin_bsp_arrange and cur.swap == builtin_bsp_swap
    and cur.grow == builtin_bsp_grow and cur.resize == builtin_bsp_resize
end

local function builtin_stack_intact()
  local cur = layouts.stack
  return cur == builtin_stack and cur.add == builtin_stack_add and cur.remove == builtin_stack_remove
    and cur.arrange == builtin_stack_arrange and cur.swap == builtin_stack_swap
    and cur.grow == builtin_stack_grow and cur.resize == builtin_stack_resize
end

-- Saving --------------------------------------------------------------------

local plain_key = {
  spaces = "spaces=",
  floating = "floating=",
  unzoomed = "unzoomed=",
  layout = "layout=",
  order = "order=",
  tree = "tree=",
  zoomed = "zoomed=",
  dir = "dir=",
  ratio = "ratio=",
  a = "a=",
  b = "b=",
  id = "id=",
  x = "x=",
  y = "y=",
  w = "w=",
  h = "h=",
}

local quoted_lit = {
  h = '"h"',
  v = '"v"',
  bsp = '"bsp"',
  stack = '"stack"',
}

local function encode(v, out, n)
  local t = type(v)
  if t == "number" then
    n = n + 1
    out[n] = mtype(v) == "integer" and tostring(v) or sformat("%.17g", v)
  elseif t == "string" then
    n = n + 1
    out[n] = quoted_lit[v] or sformat("%q", v)
  elseif t == "boolean" then
    n = n + 1
    out[n] = v and "true" or "false"
  elseif t == "table" then
    n = n + 1
    out[n] = "{"
    local len = #v
    if len > 0 then
      -- Check if dense 1..len array (such as ws.order) for compact encoding.
      local count = 0
      local dense = true
      for k in pairs(v) do
        if mtype(k) ~= "integer" or k < 1 or k > len then
          dense = false
          break
        end
        count = count + 1
      end
      if dense and count == len then
        for i = 1, len do
          n = encode(v[i], out, n)
          n = n + 1
          out[n] = ","
        end
        n = n + 1
        out[n] = "}"
        return n
      end
    end
    for k, x in pairs(v) do
      local pk = plain_key[k]
      if pk then
        n = n + 1
        out[n] = pk
      else
        n = n + 1
        out[n] = "["
        n = encode(k, out, n)
        n = n + 1
        out[n] = "]="
      end
      n = encode(x, out, n)
      n = n + 1
      out[n] = ","
    end
    n = n + 1
    out[n] = "}"
  end
  return n
end

local save_buf = {}
local save_prev_n = 0
local key_prefix = {}
local id_leaf = {}
local id_comma = {}
local store_arg = { key = STORE, value = "" }
local frame_arg = { id = 0, x = 0, y = 0, w = 0, h = 0 }
local focus_arg = { id = 0 }

local function encode_num(v)
  return mtype(v) == "integer" and tostring(v) or sformat("%.17g", v)
end

local function encode_tree(node, out, n)
  local id = node.id
  if id then
    if node.tabs then return encode(node, out, n) end
    local s = id_leaf[id]
    if not s then
      s = "{id=" .. id .. "}"
      id_leaf[id] = s
    end
    n = n + 1
    out[n] = s
    return n
  end
  local ratio = node.ratio
  if ratio == 0.5 then
    n = n + 1
    out[n] = node.dir == "h" and '{dir="h",ratio=0.5,a=' or '{dir="v",ratio=0.5,a='
  else
    n = n + 1
    out[n] = node.dir == "h" and '{dir="h",ratio=' or '{dir="v",ratio='
    n = n + 1
    out[n] = sformat("%.17g", ratio)
    n = n + 1
    out[n] = ",a="
  end
  n = encode_tree(node.a, out, n)
  n = n + 1
  out[n] = ",b="
  n = encode_tree(node.b, out, n)
  n = n + 1
  out[n] = "}"
  return n
end

local function encode_state(out)
  local n = 1
  out[1] = "{spaces={"
  local bsp_ok = builtin_bsp_intact()
  local builtins_ok = bsp_ok and builtin_stack_intact()
  for key, ws in pairs(S.spaces) do
    local kp = key_prefix[key]
    if not kp then
      kp = "[" .. sformat("%q", key) .. "]={layout="
      key_prefix[key] = kp
    end
    n = n + 1
    out[n] = kp
    local ws_layout = ws.layout
    n = n + 1
    out[n] = quoted_lit[ws_layout] or sformat("%q", ws_layout)
    n = n + 1
    out[n] = ",order={"
    local ord = ws.order
    for i = 1, #ord do
      local id = ord[i]
      local s = id_comma[id]
      if not s then
        s = id .. ","
        id_comma[id] = s
      end
      n = n + 1
      out[n] = s
    end
    n = n + 1
    out[n] = "},"
    if ws.tree ~= nil then
      n = n + 1
      out[n] = "tree="
      if ws_layout == "bsp" and bsp_ok and not (custom_tree and custom_tree[ws]) then
        n = encode_tree(ws.tree, out, n)
      else
        n = encode(ws.tree, out, n)
      end
      n = n + 1
      out[n] = ","
    end
    if ws.zoomed ~= nil then
      n = n + 1
      out[n] = "zoomed="
      n = n + 1
      out[n] = tostring(ws.zoomed)
      n = n + 1
      out[n] = ","
    end
    if (custom_ws and custom_ws[ws]) or not builtins_ok or (ws_layout ~= "bsp" and ws_layout ~= "stack") then
      if ws_layout ~= "bsp" and ws_layout ~= "stack" then mark_custom_ws(ws) end
      for k, x in pairs(ws) do
        if k ~= "layout" and k ~= "order" and k ~= "tree" and k ~= "zoomed" then
          local pk = plain_key[k]
          if pk then
            n = n + 1
            out[n] = pk
          else
            n = n + 1
            out[n] = "["
            n = encode(k, out, n)
            n = n + 1
            out[n] = "]="
          end
          n = encode(x, out, n)
          n = n + 1
          out[n] = ","
        end
      end
    end
    n = n + 1
    out[n] = "},"
  end
  n = n + 1
  out[n] = "},floating={"
  for id, v in pairs(S.floating) do
    if v then
      n = n + 1
      out[n] = "["
      n = n + 1
      out[n] = tostring(id)
      n = n + 1
      out[n] = "]=true,"
    end
  end
  n = n + 1
  out[n] = "},unzoomed={"
  for id, r in pairs(S.unzoomed) do
    n = n + 1
    out[n] = "["
    n = n + 1
    out[n] = tostring(id)
    n = n + 1
    out[n] = "]={x="
    n = n + 1
    out[n] = encode_num(r.x)
    n = n + 1
    out[n] = ",y="
    n = n + 1
    out[n] = encode_num(r.y)
    n = n + 1
    out[n] = ",w="
    n = n + 1
    out[n] = encode_num(r.w)
    n = n + 1
    out[n] = ",h="
    n = n + 1
    out[n] = encode_num(r.h)
    n = n + 1
    out[n] = "},"
  end
  n = n + 1
  out[n] = "}}"
  return n
end

local function save(if_changed)
  local n = encode_state(save_buf)
  local text = tconcat(save_buf, "", 1, n)
  for i = n + 1, save_prev_n do save_buf[i] = nil end
  save_prev_n = n
  if if_changed and ssg.store(STORE) == text then return end
  store_arg.value = text
  ssg.run("store.set", store_arg)
  store_arg.value = ""
end

local function restore()
  local text = ssg.store(STORE)
  if not text then return end
  local chunk = load("return " .. text, "=" .. STORE, "t", {})
  local ok, value = pcall(chunk or error)
  if ok and type(value) == "table" and type(value.spaces) == "table" then
    S = value
    for _, ws in pairs(S.spaces) do
      if not layouts[ws.layout] then ws.layout = opts.layout end  -- a layout since removed
      if ws.tree ~= nil and not is_pure_bsp_tree(ws.tree) then mark_custom_tree(ws) end
      for k in pairs(ws) do
        if k ~= "layout" and k ~= "order" and k ~= "tree" and k ~= "zoomed" then
          mark_custom_ws(ws)
          break
        end
      end
    end
    S.floating = S.floating or {}
    S.unzoomed = S.unzoomed or {}
  end
end

-- Geometry ------------------------------------------------------------------

local function inset(r, d)
  return { x = r.x + d, y = r.y + d, w = r.w - 2 * d, h = r.h - 2 * d }
end

local function contains(r, x, y)
  return x >= r.x and x < r.x + r.w and y >= r.y and y < r.y + r.h
end

local function center(r)
  return r.x + r.w * 0.5, r.y + r.h * 0.5
end

-- The display holding a window's center, else the main one.
local function screen_of(w, screens)
  screens = screens or ssg.screens()
  local n = #screens
  if n == 1 then return screens[1] end
  local f = w.frame
  local cx, cy = f.x + f.w * 0.5, f.y + f.h * 0.5
  for i = 1, n do
    local s = screens[i]
    local sf = s.frame
    if cx >= sf.x and cx < sf.x + sf.w and cy >= sf.y and cy < sf.y + sf.h then return s end
  end
  return screens[1]
end

-- A UUID is a durable display key only if it identifies exactly one screen.
-- Keep the old numeric keys for systems without UUIDs.
local function display_id(s, screens)
  if not s then return 0 end
  if s.uuid and s.uuid ~= "" then
    for i = 1, #screens do
      if screens[i].id ~= s.id and screens[i].uuid == s.uuid then return s.id end
    end
    return "u" .. s.uuid
  end
  return s.id
end

local function screen_id_of(w, screens)
  local s = screen_of(w, screens)
  return display_id(s, screens)
end

-- Rounds the edges, not the sizes, so neighbors never overlap by a point.
local function rounded_edges(rx, ry, rw, rh)
  local x = floor(rx + 0.5)
  local y = floor(ry + 0.5)
  return x, y, floor(rx + rw + 0.5) - x, floor(ry + rh + 0.5) - y
end

local function set_frame_xywh(id, rx, ry, rw, rh)
  if rw < 1 or rh < 1 then return end
  frame_arg.id = id
  frame_arg.x, frame_arg.y, frame_arg.w, frame_arg.h = rounded_edges(rx, ry, rw, rh)
  ssg.run("window.frame", frame_arg)
end

local function set_frame(id, r)
  set_frame_xywh(id, r.x, r.y, r.w, r.h)
end

-- Desktops ------------------------------------------------------------------

-- Each Desktop on each display has its layout: "d<desktop>:<display>". With
-- "Displays have separate Spaces" off, one Desktop spans every display, and
-- each display still lays out its own windows. A window on every Desktop, or
-- a Mac where ssg cannot tell Desktops apart, has its display's: "s<display>".
local function key_for(sp, screen_id)
  if sp and sp ~= 0 then return "d" .. sp .. ":" .. screen_id end
  return "s" .. screen_id
end

-- A layout pass reads the same key repeatedly. Don't keep past Desktop IDs.
local last_key, last_space, last_screen
local function parse_key(key)
  if key == last_key then return last_space, last_screen end
  local sp, sid = key:match("^d(%d+):(.+)$")
  sid = sid or key:match("^s(.+)$")
  last_key = key
  last_space = tonumber(sp) or 0
  last_screen = tonumber(sid) or sid or 0
  return last_space, last_screen
end

local function display_options(key)
  if not opts.displays then return nil end
  local _, id = parse_key(key)
  if type(id) == "string" then return opts.displays[id:sub(2)] end
end

local function default_layout(key)
  local override = key and display_options(key)
  return override and override.layout or opts.layout
end

local function key_of(w, screens)
  return key_for(w.space, screen_id_of(w, screens))
end

local function screen_by_id(id, screens)
  for i = 1, #screens do
    local s = screens[i]
    if display_id(s, screens) == id then return s end
  end
  return nil
end

local function screen_for(key, screens)
  local _, id = parse_key(key)
  return screen_by_id(id, screens or ssg.screens())
end

-- The Desktop the focused window is on, else the main display's.
local function current_key(w, screens)
  screens = screens or ssg.screens()
  if w then return key_of(w, screens) end
  local s = screens[1]
  if not s then return nil end
  return key_for(s.space, display_id(s, screens))
end

local function classify(w)
  if opts.rules then
    for i, rule in ipairs(opts.rules) do
      if (not rule.app or rule.app == w.app) and (not rule.subrole or rule.subrole == w.subrole)
        and (not rule.title or w.title:match(rule.title)) then
        return rule.mode, "rule", i
      end
    end
  end
  if float_apps[w.app] then return "float", "app" end
  if not w.standard then return "ignore", "nonstandard" end
  return "tile", "standard"
end

local function disposition(w)
  local mode, reason, rule = classify(w)
  if mode == "ignore" then return mode, reason, rule end
  if w.minimized then return "suspended", "minimized", rule end
  if w.fullscreen then return "suspended", "fullscreen", rule end
  if w.hidden then return "suspended", "hidden", rule end
  if mode == "tile" and S.floating[w.id] then return "float", "manual", rule end
  return mode, reason, rule
end

local function managed(w)
  if opts.rules then return disposition(w) == "tile" end
  return w.standard and not w.minimized and not w.fullscreen and not w.hidden
    and not S.floating[w.id] and not float_apps[w.app]
end

local function space(key)
  local ws = S.spaces[key]
  if not ws then
    ws = { layout = default_layout(key), order = {} }
    S.spaces[key] = ws
  end
  return ws
end

local function index_of(list, id)
  for i = 1, #list do
    if list[i] == id then return i end
  end
  return nil
end

-- The managed windows on screen on a Desktop, by id (and their count).
local function present(key, windows, screens)
  screens = screens or ssg.screens()
  windows = windows or ssg.windows()
  local target_sp, target_sid = parse_key(key)
  local single = #screens == 1 and display_id(screens[1], screens) == target_sid
  local out = {}
  local count = 0
  for i = 1, #windows do
    local w = windows[i]
    if (w.space or 0) == target_sp and managed(w) and (single or screen_id_of(w, screens) == target_sid) then
      out[w.id] = w
      count = count + 1
    end
  end
  return out, count
end

-- Layouts -------------------------------------------------------------------
-- Each layout keeps its own state in the Desktop's table and has:
--   add(ws, id, near, area)   a window joins; `near` is a window to place it by
--   remove(ws, id)            a window leaves
--   arrange(ws, ids, area)    frames for the windows in `ids` (an id set),
--                             within `area`, gaps not yet taken off
--   swap(ws, a, b)            two windows trade places
--   grow(ws, id, delta, ids)  the window's share grows by delta; ids are on screen
--   resize(ws, id, target, frame, area)  you dragged its edge from target to frame

-- stack: no state but the order.
layouts.stack = {
  add = function() end,
  remove = function() end,
  arrange = function(_, ids, area)
    local out = {}
    for id in pairs(ids) do out[id] = area end
    return out
  end,
  swap = function() end,
  grow = function() end,
  resize = function() end,
}
builtin_stack = layouts.stack
builtin_stack_add = builtin_stack.add
builtin_stack_remove = builtin_stack.remove
builtin_stack_arrange = builtin_stack.arrange
builtin_stack_swap = builtin_stack.swap
builtin_stack_grow = builtin_stack.grow
builtin_stack_resize = builtin_stack.resize

-- A scroll strip keeps overflow reachable without parking windows outside
-- the screen. The window at the leading edge anchors the viewport.
local scroll = {
  add = function(ws, id) ws.anchor = id end,
  remove = function(ws, id) if ws.anchor == id then ws.anchor = nil end end,
  grow = function() end,
  resize = function() end,
  -- Both keys and drops exchange columns in ws.order. Keep the viewport
  -- anchored at the same index when one of the two windows was its anchor.
  swap = function(ws, a, b)
    if ws.anchor == a then ws.anchor = b elseif ws.anchor == b then ws.anchor = a end
  end,
}

local function visible_order(ws, ids)
  local order = {}
  for _, id in ipairs(ws.order) do
    if ids[id] then order[#order + 1] = id end
  end
  return order
end

local function scroll_viewport(ws, ids, area)
  local order = visible_order(ws, ids)
  local count = min(#order, opts.columns)
  if count == 0 then return order, 1, 0 end
  -- Reduce the viewport before a wide app can push the last column past
  -- the right edge. Overflow members still participate in this constraint.
  local minimum = 1
  for _, id in ipairs(order) do minimum = max(minimum, ids[id].min_w or 0) end
  count = max(1, min(count, floor(area.w / (ceil(minimum) + opts.gap))))
  local start = min(index_of(order, ws.anchor) or 1, #order - count + 1)
  return order, start, count
end

scroll.arrange = function(ws, ids, area)
  local order, start, count = scroll_viewport(ws, ids, area)
  if count == 0 then return {} end
  local frames = {}
  local width = area.w / count
  for i, id in ipairs(order) do
    local slot = max(0, min(i - start, count - 1))
    frames[id] = { x = area.x + slot * width, y = area.y, w = width, h = area.h }
  end
  return frames
end
layouts.scroll = scroll
local scroll_add, scroll_remove, scroll_arrange = scroll.add, scroll.remove, scroll.arrange
local scroll_swap, scroll_grow, scroll_resize = scroll.swap, scroll.grow, scroll.resize

local function builtin_scroll_intact()
  return layouts.scroll == scroll and scroll.add == scroll_add and scroll.remove == scroll_remove
    and scroll.arrange == scroll_arrange and scroll.swap == scroll_swap and scroll.grow == scroll_grow
    and scroll.resize == scroll_resize
end

-- BSP leaves have a representative id. A grouped leaf also keeps all
-- members, including that representative, in tab order.
local bsp = {}

local function member(n, id)
  return n.id == id or (n.tabs and index_of(n.tabs, id))
end

local function same_xywh(a, rx, ry, rw, rh)
  return abs(a.x - rx) < 1 and abs(a.y - ry) < 1 and abs(a.w - rw) < 1 and abs(a.h - rh) < 1
end

local function limited_size(w, width, height)
  if w.max_w and w.max_w > 0 then width = min(width, w.max_w) end
  if w.max_h and w.max_h > 0 then height = min(height, w.max_h) end
  return width, height
end

local function place(w, x, y, width, height)
  width, height = limited_size(w, width, height)
  if w.home and same_xywh(w.frame, x, y, width, height) and same_xywh(w.home, x, y, width, height) then return end
  set_frame_xywh(w.id, x, y, width, height)
end

-- Mark the visible children of each split. Return the space needed by the
-- visible subtree, including the two half-gaps on each leaf. Temporary
-- constraints never overwrite a user's chosen split ratio.
local vis_hits = 0

local function mark_visible(n, ids, vis)
  if not n then return nil end
  if n.id then
    local mw, mh = 0, 0
    if n.tabs then
      for _, id in ipairs(n.tabs) do
        local w = ids[id]
        if w then
          vis_hits = vis_hits + 1
          mw, mh = max(mw, w.min_w or 0, 1), max(mh, w.min_h or 0, 1)
        end
      end
      if mw == 0 then return nil end
    else
      local w = ids[n.id]
      if not w then return nil end
      vis_hits = vis_hits + 1
      mw, mh = w.min_w or 0, w.min_h or 0
    end
    mw, mh = (mw > 1 and ceil(mw) or 1) + opts.gap, (mh > 1 and ceil(mh) or 1) + opts.gap
    return mw, mh, mw, mh
  end
  -- Each child contributes both its preferred minimum (all splits intact)
  -- and its smallest usable size if we have to stack descendants.
  local aw, ah, ax, ay = mark_visible(n.a, ids, vis)
  local bw, bh, bx, by = mark_visible(n.b, ids, vis)
  if not bw then
    if aw then vis[n] = 1 end
    return aw, ah, ax, ay
  end
  if not aw then
    vis[n] = 2
    return bw, bh, bx, by
  end
  local horizontal = n.dir == "h"
  local first, second = horizontal and aw or ah, horizontal and bw or bh
  -- Ordinary unconstrained splits need no temporary bounds table.
  local minimum = opts.gap + 1
  vis[n] = first == minimum and second == minimum and 3
    or { first, second, horizontal and ax or ay, horizontal and bx or by }
  local floor_w, floor_h = ax > bx and ax or bx, ay > by and ay or by
  if horizontal then return aw + bw, ah > bh and ah or bh, floor_w, floor_h end
  return aw > bw and aw or bw, ah + bh, floor_w, floor_h
end

-- Use exactly the same geometry to apply a layout, resolve a drop target,
-- and interpret a dragged edge. Ordinary placement needs no leaf rects.
local function bsp_walk(n, vis, x, y, w, h, ids, frames, rects, only)
  if n.id then
    local gap = opts.gap
    if not n.tabs and not frames and not rects then
      if not only or only == n.id then place(ids[n.id], x + gap * 0.5, y + gap * 0.5, w - gap, h - gap) end
      return
    end
    local rect = (frames or rects) and { x = x, y = y, w = w, h = h }
    if rects then rects[n] = rect end
    for i = 1, n.tabs and #n.tabs or 1 do
      local id = n.tabs and n.tabs[i] or n.id
      if ids[id] and (not only or only == id) then
        if frames then
          frames[id] = rect
        elseif not rects then
          place(ids[id], x + gap * 0.5, y + gap * 0.5, w - gap, h - gap)
        end
      end
    end
    return
  end
  local mark = vis[n]
  if mark == 1 or mark == 2 then
    bsp_walk(mark == 1 and n.a or n.b, vis, x, y, w, h, ids, frames, rects, only)
    return
  end
  local first, second = opts.gap + 1, opts.gap + 1
  if mark ~= 3 then first, second = mark[1], mark[2] end
  local horizontal = n.dir == "h"
  local span = horizontal and w or h
  if first + second > span and mark ~= 3 then
    -- Keep this split whenever its children can fit by stacking deeper in
    -- the tree. Relax just one child if that leaves the other intact.
    if first + mark[4] <= span then second = mark[4]
    elseif mark[3] + second <= span then first = mark[3]
    else first, second = mark[3], mark[4] end
  end
  if first + second > span then
    -- No feasible split. Stack just this branch until the constraints ease.
    bsp_walk(n.a, vis, x, y, w, h, ids, frames, rects, only)
    bsp_walk(n.b, vis, x, y, w, h, ids, frames, rects, only)
    return
  end
  if rects then rects[n] = { x = x, y = y, w = w, h = h } end
  local cut = span * n.ratio
  if cut < first then cut = first elseif cut > span - second then cut = span - second end
  if horizontal then
    bsp_walk(n.a, vis, x, y, cut, h, ids, frames, rects, only)
    bsp_walk(n.b, vis, x + cut, y, w - cut, h, ids, frames, rects, only)
  else
    bsp_walk(n.a, vis, x, y, w, cut, ids, frames, rects, only)
    bsp_walk(n.b, vis, x, y + cut, w, h - cut, ids, frames, rects, only)
  end
end

-- The path from the root to the leaf holding id: { {node, "a" or "b"}, ... }.
local function path_to(n, id, path)
  path = path or {}
  if not n then return nil end
  if n.id then return member(n, id) and path or nil end
  local d = #path + 1
  local entry = { n, "a" }
  path[d] = entry
  if path_to(n.a, id, path) then return path end
  entry[2] = "b"
  if path_to(n.b, id, path) then return path end
  path[d] = nil
  return nil
end

local function find_leaf(n, id)
  if not n then return nil end
  if n.id then return member(n, id) and n or nil end
  return find_leaf(n.a, id) or find_leaf(n.b, id)
end

local function collect_leaves(n, set)
  if not n then return end
  if n.id then
    set[n.id] = true
    if n.tabs then for _, id in ipairs(n.tabs) do set[id] = true end end
  else
    collect_leaves(n.a, set)
    collect_leaves(n.b, set)
  end
end

-- Single-pass scan for bsp.add: checks if `id` already exists, finds `near`
-- leaf with its dimensions, and tracks the largest leaf with its dimensions,
-- using module upvalues for zero table allocations.
local sa_exists, sa_near_leaf, sa_near_w, sa_near_h, sa_best_sz, sa_best_leaf, sa_best_w, sa_best_h

local function scan_add(n, id, near, w, h)
  local nid = n.id
  if nid then
    if member(n, id) then
      sa_exists = true
      return
    end
    if near and member(n, near) then
      sa_near_leaf = n
      sa_near_w = w
      sa_near_h = h
    end
    local sz = w * h
    if sz > sa_best_sz then
      sa_best_sz = sz
      sa_best_leaf = n
      sa_best_w = w
      sa_best_h = h
    end
    return
  end
  if n.dir == "h" then
    local sw = w * n.ratio
    scan_add(n.a, id, near, sw, h)
    if sa_exists then return end
    scan_add(n.b, id, near, w - sw, h)
  else
    local sh = h * n.ratio
    scan_add(n.a, id, near, w, sh)
    if sa_exists then return end
    scan_add(n.b, id, near, w, h - sh)
  end
end

bsp.add = function(ws, id, near, area)
  if not ws.tree then
    ws.tree = { id = id }
    return
  end
  sa_exists = false
  sa_near_leaf = nil
  sa_best_sz = -1
  sa_best_leaf = nil
  scan_add(ws.tree, id, near, area.w, area.h)
  local target = sa_near_leaf or sa_best_leaf
  local rw = sa_near_leaf and sa_near_w or sa_best_w
  local rh = sa_near_leaf and sa_near_h or sa_best_h
  local exists = sa_exists
  sa_near_leaf = nil
  sa_best_leaf = nil
  if exists or not target then return end
  target.dir = rw >= rh and "h" or "v"
  target.ratio = 0.5
  target.a = { id = target.id, tabs = target.tabs }
  target.tabs = nil
  target.b = { id = id }
  target.id = nil
end

bsp.remove = function(ws, id)
  local path = path_to(ws.tree, id)
  if not path then return end
  local leaf = #path == 0 and ws.tree or path[#path][1][path[#path][2]]
  if leaf.tabs then
    tremove(leaf.tabs, index_of(leaf.tabs, id))
    leaf.id = leaf.tabs[1]
    if #leaf.tabs == 1 then leaf.tabs = nil end
    return
  end
  if #path == 0 then
    ws.tree = nil
    return
  end
  local parent, side = path[#path][1], path[#path][2]
  local sibling = parent[side == "a" and "b" or "a"]
  for k in pairs(parent) do parent[k] = nil end
  for k, v in pairs(sibling) do parent[k] = v end
end

bsp.arrange = function(ws, ids, area)
  local frames = {}
  local in_tree = {}
  collect_leaves(ws.tree, in_tree)
  -- Windows that joined while this Desktop used another layout.
  for _, id in ipairs(ws.order) do
    if ids[id] and not in_tree[id] then
      bsp.add(ws, id, nil, area)
      in_tree[id] = true
    end
  end
  if ws.tree then
    local vis = {}
    if mark_visible(ws.tree, ids, vis) then
      bsp_walk(ws.tree, vis, area.x, area.y, area.w, area.h, ids, frames, nil)
    end
  end
  return frames
end

bsp.swap = function(ws, a, b)
  local la, lb = find_leaf(ws.tree, a), find_leaf(ws.tree, b)
  if la and lb then
    la.id, lb.id = lb.id, la.id
    la.tabs, lb.tabs = lb.tabs, la.tabs
  end
end

local function clamp(v)
  return max(0.1, min(0.9, v))
end

local function shows_any(n, ids)
  if not n then return false end
  if n.id then
    if n.tabs then
      for _, id in ipairs(n.tabs) do if ids[id] then return true end end
    end
    return ids[n.id] ~= nil
  end
  return shows_any(n.a, ids) or shows_any(n.b, ids)
end

-- Grows the nearest split with a window on screen on the other side: a split
-- whose other side is all minimized or hidden is not on screen.
bsp.grow = function(ws, id, delta, ids)
  local path = path_to(ws.tree, id)
  if not path then return end
  for i = #path, 1, -1 do
    local node, side = path[i][1], path[i][2]
    if shows_any(node[side == "a" and "b" or "a"], ids) then
      node.ratio = clamp(node.ratio + (side == "a" and delta or -delta))
      return
    end
  end
end

-- The edge you dragged moves the nearest split along that edge.
bsp.resize = function(ws, id, target, frame, area, ids)
  local path = path_to(ws.tree, id)
  if not path then return end
  local rects = {}
  if ws.tree then
    local vis = {}
    if mark_visible(ws.tree, ids, vis) then
      bsp_walk(ws.tree, vis, area.x, area.y, area.w, area.h, ids, nil, rects)
    end
  end
  local function move(dir, side, edge)
    for i = #path, 1, -1 do
      local node, s = path[i][1], path[i][2]
      local r = rects[node]
      if node.dir == dir and s == side and r then
        if dir == "h" then
          node.ratio = clamp((edge - r.x) / r.w)
        else
          node.ratio = clamp((edge - r.y) / r.h)
        end
        return
      end
    end
  end
  local slack = 2 + opts.gap
  if abs((frame.x + frame.w) - (target.x + target.w)) > slack then move("h", "a", frame.x + frame.w + opts.gap / 2) end
  if abs(frame.x - target.x) > slack then move("h", "b", frame.x - opts.gap / 2) end
  if abs((frame.y + frame.h) - (target.y + target.h)) > slack then move("v", "a", frame.y + frame.h + opts.gap / 2) end
  if abs(frame.y - target.y) > slack then move("v", "b", frame.y - opts.gap / 2) end
end

layouts.bsp = bsp
builtin_bsp = bsp
builtin_bsp_add = bsp.add
builtin_bsp_remove = bsp.remove
builtin_bsp_arrange = bsp.arrange
builtin_bsp_swap = bsp.swap
builtin_bsp_grow = bsp.grow
builtin_bsp_resize = bsp.resize

M.layouts = layouts

-- Arranging -----------------------------------------------------------------

local function leave(ws, id)
  local i = index_of(ws.order, id)
  if not i then return false end
  tremove(ws.order, i)
  local layout = layouts[ws.layout] or layouts.stack
  layout.remove(ws, id)
  if ws.sizing then ws.sizing[id] = nil end
  if ws.zoomed == id then ws.zoomed = nil end
  return true
end

-- Moving between displays can keep the same Space and produce no window.state
-- hook. A window discovered by a layout or by cycle still has just one owner.
local function add_to_order(ws, id, in_order)
  if in_order then
    if in_order[id] then return false end
  elseif index_of(ws.order, id) then
    return false
  end
  for _, other in pairs(S.spaces) do
    if other ~= ws then leave(other, id) end
  end
  ws.order[#ws.order + 1] = id
  if in_order then in_order[id] = true end
  return true
end

local function order_set(ws)
  local set = {}
  local ord = ws.order
  for i = 1, #ord do set[ord[i]] = true end
  return set
end

-- The snapshot supplies the admission order. Native ids are sparse and
-- traversing their Lua hash table produces a different tree across runs.
local function admit(ws, ids, windows)
  local in_order = order_set(ws)
  for i = 1, #windows do
    local id = windows[i].id
    if ids[id] then add_to_order(ws, id, in_order) end
  end
end

-- Shared by drag prediction and release. Callers supply the workspace,
-- including any new members, so the preview can use a private copy.
local function compute(ws, ids, s)
  local half_gap = opts.gap * 0.5
  local area = inset(s.visible, half_gap)
  local frames = (layouts[ws.layout] or layouts.stack).arrange(ws, ids, area)
  if ws.zoomed and ids[ws.zoomed] then frames[ws.zoomed] = area end
  for id, r in pairs(frames) do
    frames[id] = inset(r, half_gap)
  end
  return frames, area
end

local vis_buf = {}

local function single_options(key)
  local override = display_options(key)
  return override and override.single or opts.single
end

-- Stack leaves manual snaps alone, including snaps whose dimensions
-- happen to match the automatic single-window size.
local function set_sizing(ws, id, mode)
  if not ws.sizing then
    if not mode then return end
    ws.sizing = {}
    mark_custom_ws(ws)
  end
  ws.sizing[id] = mode
end

-- Puts a Desktop's windows where its layout says; with `only`, just that
-- one. A window already there, and set there by ssg, is left alone; one you
-- resized into place is set anyway, so ssg records it as its home.
local function arrange(key, only, windows, screens, pre_ids, pre_screen, pre_count)
  local ws = S.spaces[key]
  if not ws then return end
  local s = pre_screen or screen_for(key, screens)
  if not s then return end
  windows = windows or ssg.windows()
  local ids, id_count
  if pre_ids then
    ids = pre_ids
    if pre_count then
      id_count = pre_count
    else
      id_count = 0
      for _ in pairs(ids) do id_count = id_count + 1 end
    end
  else
    ids, id_count = present(key, windows, screens)
  end
  admit(ws, ids, windows)
  local layout = layouts[ws.layout] or layouts.stack
  local gap = opts.gap
  local half_gap = gap * 0.5
  local v = s.visible
  local ax, ay, aw, ah = v.x + half_gap, v.y + half_gap, v.w - gap, v.h - gap

  if id_count == 1 and not (ws.zoomed and ids[ws.zoomed]) then
    local single = single_options(key)
    if single then
      local _, win = next(ids)
      if not win then return end
      local available = aw - gap
      local target = min(available * (single.width or 1), single.max_width or available)
      local width = min(available, max(1, target, win.min_w or 0))
      if win.max_w and win.max_w > 0 then width = min(width, win.max_w) end
      if single.center ~= false then ax = ax + (available - width) * 0.5 end
      aw = width + gap
    end
  end

  -- Fast scalar path for unmodified built-in bsp and stack layouts (zero rect tables).
  if layout == builtin_bsp and layout.arrange == builtin_bsp_arrange and layout.add == builtin_bsp_add
    and not (ws.zoomed and ids[ws.zoomed]) then
    if id_count == 0 then return end
    vis_hits = 0
    local has_vis = ws.tree ~= nil and mark_visible(ws.tree, ids, vis_buf)
    if vis_hits < id_count then
      for k in pairs(vis_buf) do vis_buf[k] = nil end
      local in_tree = {}
      collect_leaves(ws.tree, in_tree)
      local area_tbl = { x = ax, y = ay, w = aw, h = ah }
      for _, id in ipairs(ws.order) do
        if ids[id] and not in_tree[id] then
          bsp.add(ws, id, nil, area_tbl)
          in_tree[id] = true
        end
      end
      vis_hits = 0
      has_vis = ws.tree ~= nil and mark_visible(ws.tree, ids, vis_buf)
    end
    if has_vis then
      bsp_walk(ws.tree, vis_buf, ax, ay, aw, ah, ids, nil, nil, only)
    end
    for k in pairs(vis_buf) do vis_buf[k] = nil end
    return
  elseif layout == builtin_stack and layout.arrange == builtin_stack_arrange then
    local single = single_options(key)
    for id, win in pairs(ids) do
      local sizing = ws.sizing and ws.sizing[id]
      if sizing ~= "manual" and (not only or id == only or (type(only) == "table" and only[id])
        or sizing == "single" or (single and id_count == 1)) then
        place(win, ax + half_gap, ay + half_gap, aw - gap, ah - gap)
        if single then set_sizing(ws, id, id_count == 1 and "single" or nil) end
      end
    end
    return
  end

  local frames = layout.arrange(ws, ids, { x = ax, y = ay, w = aw, h = ah })
  if ws.zoomed and ids[ws.zoomed] then frames[ws.zoomed] = { x = ax, y = ay, w = aw, h = ah } end
  for id, r in pairs(frames) do
    if ids[id] and (not only or id == only or (type(only) == "table" and only[id])) then
      place(ids[id], r.x + half_gap, r.y + half_gap, r.w - gap, r.h - gap)
    end
  end
end

-- Which Desktop's order holds a window: its key and table.
---@return string? key
---@return table? ws
local function holder(id)
  for key, ws in pairs(S.spaces) do
    if index_of(ws.order, id) then return key, ws end
  end
  return nil
end

local function join(key, w, near, screens)
  local ws = space(key)
  if not add_to_order(ws, w.id) then return ws end
  local s = screen_for(key, screens) or screen_of(w, screens)
  if s then (layouts[ws.layout] or layouts.stack).add(ws, w.id, near, inset(s.visible, opts.gap * 0.5)) end
  return ws
end

-- Layout history ------------------------------------------------------------
-- History is bounded across all Desktops and lives only in this Lua state.
-- Capture just the affected Desktop. Reconstruct frames from its restored BSP
-- where possible; stack and manually floated windows keep their own frames.
local past, future = {}, {}
local history_serial = 0

-- A split contributes its direction and ratio, a leaf its id or tab list.
-- When only a few values change, keep their indexes in the preorder array.
-- Always compare to a full array so one step never pins a chain of history.
local empty_tree = {}
local function pack_tree(n, out, i, base)
  if n.id then
    if n.tabs or base[i] ~= n.id then out[i] = n.tabs and { tunpack(n.tabs) } or n.id end
    return i + 1
  end
  if base[i] ~= n.dir then out[i] = n.dir end
  if base[i + 1] ~= n.ratio then out[i + 1] = n.ratio end
  return pack_tree(n.b, out, pack_tree(n.a, out, i + 2, base), base)
end

local function unpack_tree(data, i, base)
  local value = data[i] or base[i]
  if type(value) == "number" then return { id = value }, i + 1 end
  if type(value) == "table" then return { id = value[1], tabs = { tunpack(value) } }, i + 1 end
  local a, j = unpack_tree(data, i + 2, base)
  local b, k = unpack_tree(data, j, base)
  return { dir = value, ratio = data[i + 1] or base[i + 1], a = a, b = b }, k
end

local function latest_checkpoint(stack, key)
  for i = #stack, 1, -1 do
    local step = stack[i]
    if step.key == key and step.ws then return step end
  end
end

local function same_order(a, b)
  if #a ~= #b then return false end
  for i = 1, #a do if a[i] ~= b[i] then return false end end
  return true
end

local function supports_history(ws)
  return ws and (ws.layout == "bsp" or ws.layout == "stack" or ws.layout == "scroll")
    and not (custom_tree and custom_tree[ws])
    and builtin_bsp_intact() and builtin_stack_intact() and builtin_scroll_intact()
end

local function checkpoint(key, screens, windows)
  local ws = space(key)
  local screen = screen_for(key, screens)
  if not screen or not supports_history(ws) then return nil end
  local prev = latest_checkpoint(past, key) or latest_checkpoint(future, key)
  local order = prev and prev.ws.order
  local visible = screen.visible
  local v = prev and prev.visible
  if v and v.x == visible.x and v.y == visible.y and v.w == visible.w and v.h == visible.h then visible = v end
  local step = {
    key = key, visible = visible,
    ws = { layout = ws.layout, order = order and same_order(order, ws.order) and order or { tunpack(ws.order) },
           zoomed = ws.zoomed, anchor = ws.anchor },
    generations = {}, count = 0,
  }
  if ws.tree then
    local base = order and #order == #ws.order and prev.tree
    local out = {}
    pack_tree(ws.tree, out, 1, base or empty_tree)
    step.tree = base or out
    if base and next(out) then step.edits = out end
  end
  if ws.sizing then
    step.ws.sizing = {}
    for id, mode in pairs(ws.sizing) do step.ws.sizing[id] = mode end
  end
  local sp = parse_key(key)
  local single = #screens == 1
  local generations = prev and prev.generations
  for i = 1, #windows do
    local w = windows[i]
    if w.space == sp and (single or screen_of(w, screens) == screen) and classify(w) == "tile" then
      local id = w.id
      local generation = w.generation or 0
      step.generations[id] = generation
      step.count = step.count + 1
      if generations and generations[id] ~= generation then generations = nil end
      if S.floating[id] then
        step.floated = step.floated or {}
        step.floated[id] = true
      end
      if S.unzoomed[id] then
        step.unzoomed = step.unzoomed or {}
        step.unzoomed[id] = S.unzoomed[id]
      end
      if S.floating[id] or ws.layout == "stack" then
        step.frames = step.frames or {}
        step.frames[id] = w.frame
      end
    end
  end
  if generations and step.count == prev.count then step.generations = generations end
  return step
end

-- Both stacks share the budget, even when undoing on one Desktop and
-- editing another. Each stack stays in order of its last insertion.
local function push_step(stack, step)
  if #past + #future >= opts.history then
    local oldest = past
    if not past[1] or (future[1] and future[1].serial < past[1].serial) then oldest = future end
    tremove(oldest, 1)
  end
  history_serial = history_serial + 1
  step.serial = history_serial
  stack[#stack + 1] = step
end

-- A snap or manual zoom changes only one frame. In particular, undoing a
-- snap on a floating app must neither admit it nor rebuild the Desktop.
local function frame_step(key, screens, w)
  local screen = screen_for(key, screens)
  if not screen then return nil end
  local ws = S.spaces[key]
  return {
    key = key, visible = screen.visible, id = w.id, generation = w.generation,
    frame = w.frame, unzoomed = S.unzoomed[w.id],
    sizing = ws and ws.sizing and ws.sizing[w.id],
  }
end

local function remember(key, screens, windows, direct)
  if opts.history == 0 then return end
  local step
  if direct then step = frame_step(key, screens, direct)
  else step = checkpoint(key, screens, windows or ssg.windows()) end
  if not step then return end
  for i = #future, 1, -1 do if future[i].key == key then tremove(future, i) end end
  push_step(past, step)
end

-- Status and execution use the very same eligibility check. A missing
-- step with an index is permanently stale. A temporary obstruction (an
-- extra window, changed work area or hidden app) can be retried later.
local function replay_target(from, key, screen, screens, windows)
  local step, index
  for i = #from, 1, -1 do
    if from[i].key == key then step, index = from[i], i break end
  end
  if not step then return nil end
  local v = screen.visible
  if not same_xywh(step.visible, v.x, v.y, v.w, v.h) then return nil end
  if step.id then
    for _, w in ipairs(windows) do
      if w.id == step.id and w.generation == step.generation then
        if key_of(w, screens) ~= key then return nil end
        local mode = disposition(w)
        if mode == "ignore" or mode == "suspended" then return nil end
        return step, index, w
      end
    end
    return nil, index
  end
  if not supports_history(S.spaces[key]) then return nil end
  local sp = parse_key(key)
  for _, w in ipairs(windows) do
    if w.space == sp and screen_of(w, screens) == screen and classify(w) == "tile" then
      local generation = step.generations[w.id]
      if not generation then return nil end
      if generation ~= w.generation then return nil, index end
    end
  end
  return step, index
end

local function replay(from, to)
  local screens = ssg.screens()
  local key = current_key(ssg.focused(), screens)
  local screen = key and screen_for(key, screens)
  if not screen then return end
  local windows = ssg.windows()
  local step, index, w = replay_target(from, key, screen, screens, windows)
  if not step then
    if index then tremove(from, index) end
    return
  end
  if w then
    local current = frame_step(key, screens, w)
    if not current then return end
    tremove(from, index)
    push_step(to, current)
    local ws = S.spaces[key]
    if ws then set_sizing(ws, w.id, step.sizing) end
    S.unzoomed[w.id] = step.unzoomed
    set_frame(w.id, step.frame)
    save()
    return
  end
  local now = checkpoint(key, screens, windows)
  if not now then return end
  tremove(from, index)
  push_step(to, now)
  local restored = step.ws
  -- Only snapshots share arrays. The live workspace always gets its own.
  restored.order = { tunpack(restored.order) }
  if step.tree then restored.tree = unpack_tree(step.edits or step.tree, 1, step.tree) end
  for i = #restored.order, 1, -1 do
    local id = restored.order[i]
    if not now.generations[id] then leave(restored, id) end
  end
  -- Keep any extension fields on the live workspace.
  local ws = space(key)
  -- A window can return to this display before the next state hook.
  -- Remove stale memberships before installing the restored tree.
  local restored_ids = order_set(restored)
  for other_key, other in pairs(S.spaces) do
    if other ~= ws then
      local changed = false
      for i = #other.order, 1, -1 do
        local id = other.order[i]
        if restored_ids[id] and leave(other, id) then changed = true end
      end
      if changed then
        if other.layout ~= "stack" then arrange(other_key, nil, windows, screens)
        elseif single_options(other_key) then arrange(other_key, {}, windows, screens) end
      end
    end
  end
  ws.layout, ws.order, ws.tree = restored.layout, restored.order, restored.tree
  ws.zoomed, ws.anchor, ws.sizing = restored.zoomed, restored.anchor, restored.sizing
  for _, w in ipairs(windows) do
    local id = w.id
    if now.generations[id] then
      S.floating[id] = step.floated and step.floated[id]
      S.unzoomed[id] = step.unzoomed and step.unzoomed[id]
      local r = step.frames and step.frames[id]
      if r and not w.minimized and not w.fullscreen and not w.hidden then place(w, r.x, r.y, r.w, r.h) end
    end
  end
  if ws.layout ~= "stack" then arrange(key, nil, windows, screens) end
  save()
end

function M.undo() replay(past, future) end
function M.redo() replay(future, past) end

-- Hooks ---------------------------------------------------------------------

-- AppKit can shorten a window to the whole available height and push it
-- against the menu bar. When the Dock lets go, repair just those windows
-- and any tiled in the meantime. Keep a snapped window's horizontal edges.
local function restore_height(w, old, v)
  local f, gap = w.frame, opts.gap
  local clipped = abs(f.h - old.h) < 1 and (f.y == old.y or f.y == old.y + gap)
  local tiled = abs(f.h - (old.h - 2 * gap)) < 1 and f.y == old.y + gap
  if not clipped and not tiled then return end
  local home = w.home
  if clipped and home and home.x == f.x and home.w == f.w and home.h > f.h
    and home.y >= v.y and home.y + home.h <= v.y + v.h then
    set_frame(w.id, home)
  else
    local full = v.w - 2 * gap
    local half = (full - gap) / 2
    local left = abs(f.x - v.x - gap) < 1
    local right = abs(f.x + f.w - (v.x + v.w - gap)) < 1
    if (left and right) or ((left or right) and abs(f.w - half) < 1) then
      set_frame_xywh(w.id, f.x, v.y + gap, f.w, v.h - 2 * gap)
    end
  end
end

local function bottom_released(before, s)
  if before.space ~= s.space then return false end
  local old, v, frame = before.visible, s.visible, s.frame
  return same_xywh(before.frame, frame.x, frame.y, frame.w, frame.h)
    and v.y + v.h == frame.y + frame.h and old.h < v.h
    and old.x == v.x and old.y == v.y and old.w == v.w
end

local function on_screen_changed(previous, screens)
  local windows
  for _, s in ipairs(screens) do
    local sid = display_id(s, screens)
    local before = screen_by_id(sid, previous)
    if before and bottom_released(before, s) then
      local key = key_for(s.space, sid)
      local ws = S.spaces[key]
      windows = windows or ssg.windows()
      if ws and (ws.layout == "bsp" or ws.layout == "scroll") then
        arrange(key, nil, windows, screens, nil, s)
        save()
      elseif (ws and ws.layout or default_layout(key)) == "stack" then
        for _, w in ipairs(windows) do
          if (w.space or 0) == (s.space or 0) and managed(w) and screen_of(w, screens) == s then
            restore_height(w, before.visible, s.visible)
          end
        end
      end
    end
  end
end

-- The runtime marks batches only when one reducer event dispatches the
-- same hook repeatedly, with no competing callbacks. The final call sees
-- the complete set of membership changes and can issue one reflow.
local batch
local function event_batch()
  local id, index, count = ssg.batch()
  if not id then return nil, true end
  if not batch or batch.id ~= id then
    -- A custom layout can observe how often its functions run, or issue
    -- commands of its own. Preserve callback and save order in that case.
    if not builtin_bsp_intact() or not builtin_stack_intact() or not builtin_scroll_intact() then return nil, true end
    for name in pairs(layouts) do
      if name ~= "stack" and name ~= "bsp" and name ~= "scroll" then return nil, true end
    end
    batch = { id = id, keys = {}, screens = ssg.screens() }
  end
  local b = batch
  if index == count then batch = nil end
  return b, index == count
end

local function on_created(w)
  local b, last = event_batch()
  if not b then
    if not managed(w) then return end
    local screens, f = ssg.screens(), ssg.focused()
    local key = key_of(w, screens)
    local ws = join(key, w, f and f.id ~= w.id and f.id or nil, screens)
    if ws.layout == "scroll" and builtin_scroll_intact() then ws.anchor = w.id end
    arrange(key, ws.layout == "stack" and w.id or nil, nil, screens)
    save()
    return
  end

  -- All callbacks see one snapshot. Collect the entrants, including the
  -- last scroll anchor, and arrange each Desktop only once at the end.
  if managed(w) then
    local key = key_of(w, b.screens)
    local opened = b.keys[key] or {}
    opened[w.id] = true
    b.keys[key] = opened
    local ws = space(key)
    if ws.layout == "scroll" then ws.anchor = w.id end
  end
  if not last or not next(b.keys) then return end
  local windows, f = ssg.windows(), ssg.focused()
  for key, opened in pairs(b.keys) do
    local ws = space(key)
    if ws.layout == "bsp" and f and not opened[f.id] then
      for _, win in ipairs(windows) do
        if opened[win.id] then
          join(key, win, f.id, b.screens)
          break
        end
      end
    end
    arrange(key, ws.layout == "stack" and opened or nil, windows, b.screens)
  end
  save()
end

local function reflow(keys, screens, destination, moved)
  local windows
  for key in pairs(keys) do
    local ws = S.spaces[key]
    if ws and (ws.layout ~= "stack" or single_options(key) or destination == key) then
      windows = windows or ssg.windows()
      screens = screens or ssg.screens()
      if ws.layout == "stack" then
        local ids, count = present(key, windows, screens)
        if destination == key or count == 1 or ws.sizing then
          arrange(key, destination == key and moved or {}, windows, screens, ids, nil, count)
        end
      else
        arrange(key, nil, windows, screens)
      end
    end
  end
  save()
end

local function on_closed(w)
  local b, last = event_batch()
  local keys = b and b.keys or {}
  local wid = w.id
  -- A direct frame edit cannot be replayed after its window closes. It
  -- must not block the menu from reaching an older, still usable edit.
  for _, stack in ipairs({ past, future }) do
    for i = #stack, 1, -1 do
      if stack[i].id == wid then tremove(stack, i) end
    end
  end
  S.floating[wid], S.unzoomed[wid] = nil, nil
  id_leaf[wid], id_comma[wid] = nil, nil
  -- Older saved layouts can have the same window on several displays.
  for key, ws in pairs(S.spaces) do
    if leave(ws, wid) then keys[key] = true end
  end
  if last then reflow(keys, b and b.screens) end
end

-- Minimized or restored, full screen, hidden, moved or newly constrained.
local function on_state(w)
  local b, last = event_batch()
  local keys = b and b.keys or {}
  local screens = b and b.screens or ssg.screens()
  local old = holder(w.id)
  local key = key_of(w, screens)
  if managed(w) and old ~= key then join(key, w, nil, screens) end
  keys[key] = true
  if old then keys[old] = true end
  if last then reflow(keys, screens) end
end

local function drag_keys(w, screens)
  local key = key_of(w, screens)
  local old = holder(w.id)
  if not old and w.home then old = key_of({ space = w.space, frame = w.home }, screens) end
  return key, old
end

local function resized(w, before)
  return abs(w.frame.w - before.w) > 2 or abs(w.frame.h - before.h) > 2
end

local function valid_drag_frame(f)
  return f and f.w >= 1 and f.h >= 1 and abs(f.x) <= 100000 and abs(f.y) <= 100000
    and f.w <= 100000 and f.h <= 100000
end

-- The first matching zone wins. Put the source first so its group and
-- any overlapping tiles cannot trigger a swap underneath it.
local function drop_order(ws, frames, source, ids, area)
  local order = { source }
  if ws.layout == "scroll" and builtin_scroll_intact() and not ids[ws.zoomed] then
    -- Overflow windows share the edge rectangles. The visible occupant
    -- of that column takes the drop, even when overflow has an earlier id.
    local list, start, count = scroll_viewport(ws, ids, area)
    for i = start, start + count - 1 do
      if list[i] ~= source then order[#order + 1] = list[i] end
    end
    return order
  end
  for _, id in ipairs(ws.order) do
    if id ~= source and frames[id] then order[#order + 1] = id end
  end
  return order
end

-- Swapping leaves with different minimums can move several cuts. Only
-- these trees need trial arrangements. Bound the work at drag start,
-- including minimized members and inactive branches in the size check.
local function unequal_minimums(w, ids)
  for _, other in pairs(ids) do
    if w.min_w ~= other.min_w or w.min_h ~= other.min_h then return true end
  end
  return false
end

-- Called once at drag start. Pointer motion only hit-tests these numbers
-- in the daemon. No hook runs, no membership changes and no AX calls.
function M._drop_zones(id)
  if not known_screens or not opts.drag_preview then return nil end
  local windows = ssg.windows()
  local w
  for _, win in ipairs(windows) do if win.id == id then w = win break end end
  if not w or not managed(w) or not valid_drag_frame(w.home) or not valid_drag_frame(w.frame)
    or resized(w, w.home) then return nil end
  local screens = ssg.screens()
  local key, old = drag_keys(w, screens)
  if old and old ~= key then return nil end
  local screen, ws = screen_for(key, screens), S.spaces[key]
  if not screen or not ws or (w.space ~= 0 and screen.space ~= 0 and w.space ~= screen.space)
    or not contains(screen.frame, center(w.frame)) then return nil end
  if not ((ws.layout == "bsp" and builtin_bsp_intact() and not (custom_tree and custom_tree[ws]))
    or (ws.layout == "scroll" and builtin_scroll_intact())) then return nil end
  local ids, count = present(key, windows, screens)
  if count < 2 or not ids[id] or ids[ws.zoomed] then return nil end
  local trial = ws.layout == "bsp" and unequal_minimums(w, ids)
  if trial and (#ws.order > 64 or count > 64) then return nil end

  -- The BSP arranger may create leaves for a previously unseen window.
  -- Use a private order and tree, including the same pending admissions.
  local shadow = { layout = ws.layout, order = { tunpack(ws.order) }, zoomed = ws.zoomed, anchor = ws.anchor }
  if ws.tree then
    local tree = {}
    pack_tree(ws.tree, tree, 1, empty_tree)
    shadow.tree = unpack_tree(tree, 1, empty_tree)
  end
  local known = order_set(ws)
  for _, win in ipairs(windows) do
    if ids[win.id] and not known[win.id] then shadow.order[#shadow.order + 1] = win.id end
  end
  if trial and #shadow.order > 64 then return nil end
  local frames, area = compute(shadow, ids, screen)
  local source = frames[id]
  if not source then return nil end
  local out = {}
  for _, target in ipairs(drop_order(shadow, frames, id, ids, area)) do
    local r = frames[target]
    if target == id or r.x ~= source.x or r.y ~= source.y or r.w ~= source.w or r.h ~= source.h then
      local landing = r
      if trial and target ~= id then
        bsp.swap(shadow, id, target)
        landing = compute(shadow, ids, screen)[id]
        bsp.swap(shadow, id, target)
      end
      local width, height = limited_size(w, landing.w, landing.h)
      if width < 1 or height < 1 then return nil end
      local n = #out
      out[n + 1], out[n + 2], out[n + 3], out[n + 4], out[n + 5] = target, r.x, r.y, r.w, r.h
      out[n + 6], out[n + 7], out[n + 8], out[n + 9] = rounded_edges(landing.x, landing.y, width, height)
    end
  end
  if #out > 9 then return out end
end

-- You let go of a window you dragged or resized.
local function on_changed(w)
  if not managed(w) then return end
  local screens = ssg.screens()
  local key, old = drag_keys(w, screens)
  if old and old ~= key then
    -- A drag across displays on the same Space produces no state hook.
    -- Treat it as a transfer, not a drop on a tile of the new display.
    join(key, w, nil, screens)
    reflow({ [old] = true, [key] = true }, screens, key, w.id)
    return
  end
  local ws = S.spaces[key]
  if not ws or ws.layout == "stack" then
    if opts.snap_back and w.home then set_frame(w.id, w.home) end
    return
  end
  local windows = ssg.windows()
  local s = screen_for(key, screens)
  if not s then return end
  local ids = present(key, windows, screens)
  -- A zoomed window covers every drop and resize target. Restore the
  -- dragged window without changing the hidden splits or their history.
  if ids[ws.zoomed] then
    arrange(key, w.id, windows, screens, ids, s)
    return
  end
  admit(ws, ids, windows)
  local frames, area = compute(ws, ids, s)
  if not frames[w.id] then return end
  local target = frames[w.id]
  -- Where the window really was: an app may have clamped it to a size of its
  -- own (a minimum, or whole terminal cells), and that is not a resize.
  local before = w.home or target
  if resized(w, before) then
    remember(key, screens, windows)
    layouts[ws.layout].resize(ws, w.id, before, w.frame, area, ids)
  else
    -- Dropped on another window's tile: trade places.
    local p = ssg.pointer()
    for _, id in ipairs(drop_order(ws, frames, w.id, ids, area)) do
      if contains(frames[id], p.x, p.y) then
        if id ~= w.id then
          remember(key, screens, windows)
          local a, b = index_of(ws.order, w.id), index_of(ws.order, id)
          if a and b then ws.order[a], ws.order[b] = ws.order[b], ws.order[a] end
          layouts[ws.layout].swap(ws, w.id, id)
        end
        break
      end
    end
  end
  arrange(key, nil, windows, screens, ids, s)
  save()
end

-- Setup and actions ---------------------------------------------------------

local function validate_single(single)
  if single then
    if single.width and not (single.width > 0 and single.width <= 1) then
      error("ssg.tile: single.width must be a fraction in (0, 1]", 4)
    end
    if single.max_width and not (single.max_width >= 1) then
      error("ssg.tile: single.max_width must be at least one point", 4)
    end
  end
end

---@param options? ssg.tile.Options
---@return ssg.tile
function M.setup(options)
  for k, v in pairs(options or {}) do opts[k] = v end
  if not layouts[opts.layout] then error("ssg.tile: no layout '" .. tostring(opts.layout) .. "'", 2) end
  if type(opts.drag_preview) ~= "boolean" then error("ssg.tile: drag_preview must be a boolean", 2) end
  if mtype(opts.columns) ~= "integer" or opts.columns < 1 then
    error("ssg.tile: columns must be a positive integer", 2)
  end
  if mtype(opts.history) ~= "integer" or opts.history < 0 or opts.history > 256 then
    error("ssg.tile: history must be an integer between 0 and 256", 2)
  end
  for i, rule in ipairs(opts.rules or {}) do
    if rule.mode ~= "tile" and rule.mode ~= "float" and rule.mode ~= "ignore" then
      error("ssg.tile: rule " .. i .. " needs mode tile, float or ignore", 2)
    end
    if rule.title and not pcall(string.match, "", rule.title) then
      error("ssg.tile: rule " .. i .. " has an invalid title pattern", 2)
    end
  end
  validate_single(opts.single)
  for _, display in pairs(opts.displays or {}) do
    if display.layout and not layouts[display.layout] then error("ssg.tile: unknown display layout", 2) end
    validate_single(display.single)
  end
  float_apps = {}
  for _, app in ipairs(opts.float) do float_apps[app] = true end
  restore()
  ssg.on("window.created", on_created)
  ssg.on("window.closed", on_closed)
  ssg.on("window.state", on_state)
  ssg.on("window.changed", on_changed)
  known_screens = ssg.screens()
  ssg.on("screen.changed", function()
    local previous = known_screens
    known_screens = ssg.screens()
    on_screen_changed(previous, known_screens)
  end)
  return M
end

-- The layout of the Desktop you are on.
---@return ssg.tile.Name
function M.layout_of()
  local key = current_key(ssg.focused(), ssg.screens())
  return key and (S.spaces[key] or {}).layout or default_layout(key)
end

-- Read-only menu projection. A config can require the module without
-- opting into layout hooks, so setup and a visible screen are both needed.
function M._status()
  if not known_screens then return nil end
  local screens = ssg.screens()
  local key = current_key(ssg.focused(), screens)
  local screen = key and screen_for(key, screens)
  if not screen then return nil end
  local windows = ssg.windows()
  local _, managed_count = present(key, windows, screens)
  local ws = S.spaces[key]
  return ws and ws.layout or default_layout(key), managed_count,
    replay_target(past, key, screen, screens, windows) ~= nil,
    replay_target(future, key, screen, screens, windows) ~= nil, screen.id
end

local function prune_history(stack, alive)
  for i = #stack, 1, -1 do
    local step = stack[i]
    if step.id then
      if alive[step.id] ~= step.generation then tremove(stack, i) end
    else
      -- Full snapshots already skip closed windows. A reused native id
      -- belongs to a different window and can never replay this edit.
      for id, generation in pairs(step.generations) do
        if alive[id] and alive[id] ~= generation then
          tremove(stack, i)
          break
        end
      end
    end
  end
end

-- A resume has a baseline of lifetimes. A settled Desktop switch has
-- only the current inventory, including windows on non-visible Desktops.
-- Neither is a user edit. Preserve existing splits, groups and manual snaps.
function M._reconcile(before, alive)
  if not known_screens then return end
  local screens, windows = ssg.screens(), ssg.windows()
  if #screens == 0 then return end
  known_screens, batch = screens, nil
  local function stale(id)
    return not alive[id] or (before and before[id] ~= alive[id])
  end
  for _, state in ipairs({ S.floating, S.unzoomed, id_leaf, id_comma }) do
    for id in pairs(state) do if stale(id) then state[id] = nil end end
  end
  prune_history(past, alive)
  prune_history(future, alive)

  local by_id, targets = {}, {}
  for _, w in ipairs(windows) do
    local s = screen_of(w, screens)
    if s and (w.space == 0 or s.space == 0 or w.space == s.space) and managed(w) then
      local key = key_for(w.space, display_id(s, screens))
      local t = targets[key] or { ids = {}, opened = {}, count = 0, screen = s }
      targets[key], by_id[w.id] = t, key
      t.ids[w.id], t.count = w, t.count + 1
      if before and before[w.id] ~= w.generation then
        t.opened[w.id], t.last = true, w.id
      end
    end
  end
  for key, ws in pairs(S.spaces) do
    for i = #ws.order, 1, -1 do
      local id = ws.order[i]
      local destination = by_id[id]
      if stale(id) then
        leave(ws, id)
      elseif destination and destination ~= key then
        leave(ws, id)
        targets[destination].transferred = true
      end
    end
  end
  for key, t in pairs(targets) do
    -- Merely discovering an untouched Desktop must not enroll its windows.
    if S.spaces[key] or t.last or t.transferred then
      local ws = space(key)
      if ws.layout == "scroll" and t.last then ws.anchor = t.last end
      if ws.layout ~= "stack" or t.last or single_options(key) then
        arrange(key, ws.layout == "stack" and t.opened or nil, windows, screens, t.ids, t.screen, t.count)
      elseif t.transferred then
        admit(ws, t.ids, windows)
      end
    end
  end
  if next(S.spaces) or ssg.store(STORE) then save(true) end
end

-- Inspect the decision without admitting a window or changing any layout.
---@param id integer
function M.explain(id)
  if not known_screens then return nil end
  for _, w in ipairs(ssg.windows()) do
    if w.id == id then
      local screens = ssg.screens()
      local key = key_of(w, screens)
      local screen = screen_for(key, screens)
      local ws = S.spaces[key]
      local mode, reason, rule = disposition(w)
      local leaf = ws and ws.layout == "bsp" and find_leaf(ws.tree, id)
      return {
        id = id, mode = mode, reason = reason, rule = rule,
        display = screen and screen.id, managed = mode == "tile",
        layout = ws and ws.layout or default_layout(key), desktop = key,
        group = leaf and leaf.tabs and { tunpack(leaf.tabs) } or nil,
      }
    end
  end
end

-- Menu actions are the same operations as the corresponding keybindings.
function M._action(action)
  if not known_screens then error("ssg.tile is not configured") end
  if #ssg.screens() == 0 then error("no active display") end
  if action == "undo" then M.undo()
  elseif action == "redo" then M.redo()
  else M.layout(action) end
end

-- Gives the Desktop you are on a layout, and lays its windows out.
---@param name ssg.tile.Name
function M.layout(name)
  if not layouts[name] then error("ssg.tile: no layout '" .. tostring(name) .. "'", 2) end
  local screens = ssg.screens()
  local key = current_key(ssg.focused(), screens)
  if not key then return end
  local ws = space(key)
  local windows = ssg.windows()
  remember(key, screens, windows)
  ws.layout, ws.zoomed, ws.tree, ws.anchor, ws.sizing = name, nil, nil, nil, nil
  if custom_tree then custom_tree[ws] = nil end
  if name ~= "bsp" and name ~= "stack" then mark_custom_ws(ws) end
  local s = screen_for(key, screens)
  local ids, id_count = present(key, windows, screens)
  admit(ws, ids, windows)
  if name == "bsp" and s then
    local area = inset(s.visible, opts.gap * 0.5)
    for i = 1, #ws.order do
      local id = ws.order[i]
      if ids[id] then layouts.bsp.add(ws, id, nil, area) end
    end
  end
  arrange(key, nil, windows, screens, ids, s, id_count)
  save()
end

-- The next window on this Desktop, in layout order (dir 1 or -1).
---@param dir 1|-1
function M.cycle(dir)
  local screens = ssg.screens()
  local w = ssg.focused()
  local key = current_key(w, screens)
  if not key then return end
  local ws = space(key)
  local windows = ssg.windows()
  local ids = present(key, windows, screens)
  -- Windows open before ssg started, or before this Desktop had a layout,
  -- join the order as they appear in ssg.windows().
  local changed = false
  local in_order = order_set(ws)
  for i = 1, #windows do
    local o = windows[i]
    if ids[o.id] and add_to_order(ws, o.id, in_order) then changed = true end
  end
  local list = visible_order(ws, ids)
  if #list == 0 then return end
  local i = (w and index_of(list, w.id)) or 0
  local next_id = list[((i - 1 + (dir or 1)) % #list) + 1]
  if ws.layout == "scroll" then
    ws.anchor = next_id
    arrange(key, nil, windows, screens, ids)
    changed = true
  end
  focus_arg.id = next_id
  ssg.run("window.focus", focus_arg)
  if changed then save() end
end

-- The window beside the focused one, in a direction: "left", "right", "up"
-- or "down"; nil if there is none.
local function neighbor(dir, w, windows, screens, wkey)
  w = w or ssg.focused()
  if not w then return nil end
  screens = screens or ssg.screens()
  windows = windows or ssg.windows()
  local w_sp = w.space or 0
  local w_sid
  if wkey then
    w_sp, w_sid = parse_key(wkey)
  else
    w_sid = screen_id_of(w, screens)
  end
  local cx, cy = center(w.frame)
  local best, best_d
  local ws = wkey and S.spaces[wkey]
  local leaf = ws and ws.layout == "bsp" and builtin_bsp_intact() and find_leaf(ws.tree, w.id)
  local group = leaf and leaf.tabs
  local horiz = (dir == "left" or dir == "right")
  for i = 1, #windows do
    local o = windows[i]
    if o.id ~= w.id and (o.space or 0) == w_sp and managed(o) and screen_id_of(o, screens) == w_sid
      and not (group and index_of(group, o.id)) then
      local ox, oy = center(o.frame)
      local dx, dy = ox - cx, oy - cy
      local ahead = (dir == "left" and dx < -1) or (dir == "right" and dx > 1) or (dir == "up" and dy < -1)
        or (dir == "down" and dy > 1)
      if ahead then
        local along = horiz and abs(dx) or abs(dy)
        local across = horiz and abs(dy) or abs(dx)
        local d = along + 2 * across
        if not best_d or d < best_d then best, best_d = o, d end
      end
    end
  end
  return best, w
end

local function focused_leaf()
  local w = ssg.focused()
  if not w or not managed(w) then return nil end
  local screens = ssg.screens()
  local key = key_of(w, screens)
  local ws = S.spaces[key]
  if not ws or ws.layout ~= "bsp" or not builtin_bsp_intact() then return nil end
  return find_leaf(ws.tree, w.id), ws, w, key, screens
end

-- Collect a single window into its neighbor's leaf, leaving all members
-- reachable with normal macOS switching. No windows are hidden or parked.
---@param dir ssg.tile.Dir
function M.group(dir)
  local source, ws, w, key, screens = focused_leaf()
  if not source or not ws or not w then return end
  local windows = ssg.windows()
  local other = neighbor(dir, w, windows, screens, key)
  if not other then return end
  local target = find_leaf(ws.tree, other.id)
  if not target or target == source then return end
  remember(key, screens, windows)
  bsp.remove(ws, w.id)
  -- Removing a singleton can promote its sibling into a different table.
  target = assert(find_leaf(ws.tree, other.id))
  target.tabs = target.tabs or { target.id }
  target.tabs[#target.tabs + 1] = w.id
  ws.zoomed = nil
  arrange(key, nil, windows, screens)
  save()
end

function M.ungroup()
  local leaf, ws, w, key, screens = focused_leaf()
  if not leaf or not leaf.tabs or not w then return end
  local windows = ssg.windows()
  local s = screen_for(key, screens)
  if not s then return end
  remember(key, screens, windows)
  bsp.remove(ws, w.id)
  bsp.add(ws, w.id, leaf.id, inset(s.visible, opts.gap * 0.5))
  ws.zoomed = nil
  arrange(key, nil, windows, screens)
  save()
end

local function cycle_group(delta)
  local leaf, _, w, key, screens = focused_leaf()
  if not leaf or not leaf.tabs or not w then return end
  local ids = present(key, nil, screens)
  local i = index_of(leaf.tabs, w.id)
  for step = 1, #leaf.tabs - 1 do
    local id = leaf.tabs[((i - 1 + delta * step) % #leaf.tabs) + 1]
    if ids[id] then
      ssg.run("window.focus", { id = id })
      return
    end
  end
end

function M.next_in_group() cycle_group(1) end
function M.previous_in_group() cycle_group(-1) end

---@param dir 1|-1
function M.scroll(dir)
  if M.layout_of() == "scroll" then M.cycle(dir) end
end

-- Focuses the window beside the focused one, in a direction. In stack every
-- window fills the screen, so none is beside another: it cycles instead,
-- right and down to the next, left and up to the previous.
---@param dir ssg.tile.Dir
function M.focus(dir)
  local screens = ssg.screens()
  local w = ssg.focused()
  local wkey = w and key_of(w, screens) or nil
  local key = wkey or current_key(nil, screens)
  local layout = key and (S.spaces[key] or {}).layout or default_layout(key)
  if layout == "scroll" then
    M.cycle((dir == "right" or dir == "down") and 1 or -1)
    return
  end
  local o = w and neighbor(dir, w, nil, screens, wkey) or nil
  if o then
    focus_arg.id = o.id
    ssg.run("window.focus", focus_arg)
  else
    if layout == "stack" then M.cycle((dir == "right" or dir == "down") and 1 or -1) end
  end
end

-- Snaps the focused window to a cell of its screen: fractions of the area
-- beside the menu bar and Dock. In stack this is where it stays.
---@param fx number
---@param fy number
---@param fw number
---@param fh number
function M.snap(fx, fy, fw, fh)
  local w = ssg.focused()
  if not w then return end
  local screens = ssg.screens()
  local s = screen_of(w, screens)
  local mode = disposition(w)
  if not s or mode == "ignore" or mode == "suspended" then return end
  local key = key_of(w, screens)
  remember(key, screens, nil, w)
  if mode == "tile" and single_options(key) then
    local ws = space(key)
    if ws.layout == "stack" then
      add_to_order(ws, w.id)
      set_sizing(ws, w.id, "manual")
    end
  end
  S.unzoomed[w.id] = nil
  local half_gap = opts.gap * 0.5
  local area = inset(s.visible, half_gap)
  set_frame(w.id, inset({ x = area.x + fx * area.w, y = area.y + fy * area.h, w = fw * area.w, h = fh * area.h },
    half_gap))
  save()
end

-- In stack, snaps the focused window to that half of the screen; in bsp,
-- swaps it with the window on that side.
local halves = { left = { 0, 0, 0.5, 1 }, right = { 0.5, 0, 0.5, 1 }, up = { 0, 0, 1, 0.5 }, down = { 0, 0.5, 1, 0.5 } }
---@param dir ssg.tile.Dir
function M.move(dir)
  local w = ssg.focused()
  if not w then return end
  local screens = ssg.screens()
  local key = key_of(w, screens)
  local ws = S.spaces[key]
  if not managed(w) or not ws or ws.layout == "stack" then
    M.snap(tunpack(halves[dir]))
    return
  end
  local windows = ssg.windows()
  local o
  if ws.layout == "scroll" and builtin_scroll_intact() then
    if dir ~= "left" and dir ~= "right" then return end
    local s = screen_for(key, screens)
    if not s then return end
    local ids = present(key, windows, screens)
    local order, first, count = scroll_viewport(ws, ids, inset(s.visible, opts.gap * 0.5))
    local i = index_of(order, w.id)
    if not i then return end
    local last = first + count - 1
    local adjacent = max(first, min(i, last)) + (dir == "left" and -1 or 1)
    if adjacent < first or adjacent > last then return end
    o = ids[order[adjacent]]
  else
    o = neighbor(dir, w, windows, screens, key)
  end
  if not o then return end
  remember(key, screens, windows)
  local a, b = index_of(ws.order, w.id), index_of(ws.order, o.id)
  if a and b then ws.order[a], ws.order[b] = ws.order[b], ws.order[a] end
  layouts[ws.layout].swap(ws, w.id, o.id)
  arrange(key, nil, windows, screens)
  save()
end

-- Fills the screen with the focused window, and again puts it back.
function M.zoom()
  local w = ssg.focused()
  if not w then return end
  local screens = ssg.screens()
  local key = key_of(w, screens)
  local ws = S.spaces[key]
  local mode = disposition(w)
  if mode == "ignore" or mode == "suspended" then return end
  if mode == "tile" and ws and ws.layout ~= "stack" then
    local windows = ssg.windows()
    remember(key, screens, windows)
    ws.zoomed = ws.zoomed ~= w.id and w.id or nil
    arrange(key, nil, windows, screens)
  else
    remember(key, screens, nil, w)
    local before = S.unzoomed[w.id]
    if before then
      S.unzoomed[w.id] = nil
      set_frame(w.id, before)
    else
      S.unzoomed[w.id] = w.frame
      local s = screen_of(w, screens)
      if s then set_frame(w.id, inset(s.visible, opts.gap)) end
    end
  end
  save()
end

-- Floats the focused window, out of its layout; again puts it back.
function M.float()
  local w = ssg.focused()
  if not w then return end
  local mode, reason = disposition(w)
  if mode ~= "tile" and reason ~= "manual" then return end
  local screens = ssg.screens()
  local key = key_of(w, screens)
  local windows = ssg.windows()
  remember(key, screens, windows)
  if S.floating[w.id] then
    S.floating[w.id] = nil
    join(key, w, nil, screens)
    local ws = S.spaces[key]
    if ws.layout == "stack" then
      if single_options(key) then
        local ids, count = present(key, windows, screens)
        -- Automatically sized windows are placed by arrange. A previous
        -- manual snap keeps its home, even when the window is now alone.
        local sizing = ws.sizing and ws.sizing[w.id]
        if w.home and (sizing == "manual" or (count > 1 and not sizing)) then set_frame(w.id, w.home) end
        arrange(key, {}, windows, screens, ids, nil, count)
      elseif w.home then
        set_frame(w.id, w.home)
      end
    else
      arrange(key, nil, windows, screens)
    end
  else
    S.floating[w.id] = true
    local old, ws = holder(w.id)
    if old and ws then
      -- Keep the sizing marker attached to a temporarily suspended member.
      if not (ws.layout == "stack" and ws.sizing and ws.sizing[w.id]) then leave(ws, w.id) end
      if ws.layout ~= "stack" then arrange(old, nil, windows, screens)
      elseif single_options(old) then arrange(old, {}, windows, screens) end
    end
  end
  save()
end

-- Grows the focused window's share by `delta` (opts.step if not given).
---@param delta? number
function M.grow(delta)
  local w = ssg.focused()
  if not w or not managed(w) then return end
  local screens = ssg.screens()
  local key = key_of(w, screens)
  local ws = S.spaces[key]
  if not ws or ws.layout == "stack" then return end
  local windows = ssg.windows()
  local ids, id_count = present(key, windows, screens)
  remember(key, screens, windows)
  layouts[ws.layout].grow(ws, w.id, delta or opts.step or 0.05, ids)
  arrange(key, nil, windows, screens, ids, nil, id_count)
  save()
end

-- Evens out every split on the Desktop you are on.
function M.balance()
  local screens = ssg.screens()
  local key = current_key(ssg.focused(), screens)
  local ws = key and S.spaces[key]
  if not ws or ws.layout ~= "bsp" or not ws.tree or not builtin_bsp_intact()
    or (custom_tree and custom_tree[ws]) then return end
  local function even(n)
    if n and not n.id then
      n.ratio = 0.5
      even(n.a)
      even(n.b)
    end
  end
  local windows = ssg.windows()
  remember(key, screens, windows)
  even(ws.tree)
  arrange(key, nil, windows, screens)
  save()
end

return M
