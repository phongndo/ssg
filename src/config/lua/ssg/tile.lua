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

---@alias ssg.tile.Name "stack"|"bsp"
---@alias ssg.tile.Dir "left"|"right"|"up"|"down"

---@class ssg.tile.Options
---@field layout? ssg.tile.Name for Desktops you have not set
---@field gap? number points around and between windows
---@field float? string[] bundle ids whose windows always float
---@field snap_back? boolean in stack, a dragged window goes back
---@field step? number how much tile.grow changes a split

---@class ssg.tile
local M = {}

local type = type
local pairs = pairs
local ipairs = ipairs
local tostring = tostring
local tonumber = tonumber
local floor = math.floor
local abs = math.abs
local max = math.max
local min = math.min
local mtype = math.type
local sformat = string.format
local tconcat = table.concat
local tremove = table.remove
local tunpack = table.unpack

local opts = {
  layout = "stack",   -- for Desktops you have not set
  gap = 10,           -- points around and between windows
  float = {},         -- bundle ids whose windows always float
  snap_back = true,   -- in stack, a dragged window goes back
  step = 0.05,        -- how much tile.grow changes a split
}
local float_apps = {}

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
    return count == 1 and mtype(node.id) == "integer"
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

local function save()
  local n = encode_state(save_buf)
  local text = tconcat(save_buf, "", 1, n)
  for i = n + 1, save_prev_n do save_buf[i] = nil end
  save_prev_n = n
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

local function screen_id_of(w, screens)
  local s = screen_of(w, screens)
  return s and s.id or 0
end

-- Rounds the edges, not the sizes, so neighbors never overlap by a point.
local function set_frame_xywh(id, rx, ry, rw, rh)
  local x = floor(rx + 0.5)
  local y = floor(ry + 0.5)
  frame_arg.id = id
  frame_arg.x = x
  frame_arg.y = y
  frame_arg.w = floor(rx + rw + 0.5) - x
  frame_arg.h = floor(ry + rh + 0.5) - y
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
  local sp, sid = key:match("^d(%d+):(%d+)$")
  last_key = key
  last_space = tonumber(sp) or 0
  last_screen = tonumber(sid or key:match("^s(%d+)$")) or 0
  return last_space, last_screen
end

local function key_of(w, screens)
  return key_for(w.space, screen_id_of(w, screens))
end

local function screen_by_id(id, screens)
  for i = 1, #screens do
    local s = screens[i]
    if s.id == id then return s end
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
  return key_for(s.space, s.id)
end

local function managed(w)
  return w.standard and not w.minimized and not w.fullscreen and not w.hidden
    and not S.floating[w.id] and not float_apps[w.app]
end

local function space(key)
  local ws = S.spaces[key]
  if not ws then
    ws = { layout = opts.layout, order = {} }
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
  local out = {}
  local count = 0
  for i = 1, #windows do
    local w = windows[i]
    if (w.space or 0) == target_sp and managed(w) and screen_id_of(w, screens) == target_sid then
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

-- bsp: a binary tree. A leaf is { id = n }; a split is
-- { dir = "h" (side by side) or "v" (one above the other), ratio, a, b }.
local bsp = {}

-- Marks each node with 1 (a visible), 2 (b visible), or 3 (both visible),
-- avoiding allocating a pruned tree copy. Counts matched visible leaves in
-- `vis_hits` so callers can detect missing leaves without a separate walk.
local vis_hits = 0

local function mark_visible(n, keep, vis)
  if not n then return false end
  local id = n.id
  if id then
    if keep[id] ~= nil then
      vis_hits = vis_hits + 1
      return true
    end
    return false
  end
  local ha = mark_visible(n.a, keep, vis)
  local hb = mark_visible(n.b, keep, vis)
  if ha and hb then
    vis[n] = 3
    return true
  elseif ha then
    vis[n] = 1
    return true
  elseif hb then
    vis[n] = 2
    return true
  end
  return false
end

-- Emits leaf frames (and optionally node rects) using scalar coordinates to
-- avoid allocating intermediate split rectangles.
local function bsp_walk(n, vis, x, y, w, h, frames, rects)
  if not n then return end
  if n.id then
    local r = { x = x, y = y, w = w, h = h }
    if frames then frames[n.id] = r end
    if rects then rects[n] = r end
    return
  end
  local m = vis[n]
  if not m then return end
  if m == 1 then
    bsp_walk(n.a, vis, x, y, w, h, frames, rects)
    return
  elseif m == 2 then
    bsp_walk(n.b, vis, x, y, w, h, frames, rects)
    return
  end
  if rects then rects[n] = { x = x, y = y, w = w, h = h } end
  if n.dir == "h" then
    local sw = w * n.ratio
    bsp_walk(n.a, vis, x, y, sw, h, frames, rects)
    bsp_walk(n.b, vis, x + sw, y, w - sw, h, frames, rects)
  else
    local sh = h * n.ratio
    bsp_walk(n.a, vis, x, y, w, sh, frames, rects)
    bsp_walk(n.b, vis, x, y + sh, w, h - sh, frames, rects)
  end
end

-- The path from the root to the leaf holding id: { {node, "a" or "b"}, ... }.
local function path_to(n, id, path)
  path = path or {}
  if not n then return nil end
  if n.id then return n.id == id and path or nil end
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
  if n.id then return n.id == id and n or nil end
  return find_leaf(n.a, id) or find_leaf(n.b, id)
end

local function collect_leaves(n, set)
  if not n then return end
  if n.id then
    set[n.id] = true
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
    if nid == id then
      sa_exists = true
      return
    end
    if near and nid == near then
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
  target.a = { id = target.id }
  target.b = { id = id }
  target.id = nil
end

bsp.remove = function(ws, id)
  local path = path_to(ws.tree, id)
  if not path then return end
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
  for id in pairs(ids) do
    if not in_tree[id] then
      bsp.add(ws, id, nil, area)
      in_tree[id] = true
    end
  end
  if ws.tree then
    local vis = {}
    if mark_visible(ws.tree, ids, vis) then
      bsp_walk(ws.tree, vis, area.x, area.y, area.w, area.h, frames, nil)
    end
  end
  return frames
end

bsp.swap = function(ws, a, b)
  local la, lb = find_leaf(ws.tree, a), find_leaf(ws.tree, b)
  if la and lb then la.id, lb.id = b, a end
end

local function clamp(v)
  return max(0.1, min(0.9, v))
end

local function shows_any(n, ids)
  if not n then return false end
  if n.id then return ids[n.id] ~= nil end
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
      bsp_walk(ws.tree, vis, area.x, area.y, area.w, area.h, nil, rects)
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

-- The frames a Desktop's layout gives its windows on screen, the area, and
-- the windows; nothing if ssg does not know the Desktop or its display.
---@return table<integer, ssg.Rect>? frames
---@return ssg.Rect? area
---@return ssg.tile.Ids? ids
local function compute(key, windows, screens, pre_ids, pre_screen)
  local ws = S.spaces[key]
  if not ws then return nil end
  local s = pre_screen or screen_for(key, screens)
  if not s then return nil end
  local ids = pre_ids or present(key, windows, screens)
  local in_order = order_set(ws)
  for id in pairs(ids) do add_to_order(ws, id, in_order) end
  local half_gap = opts.gap * 0.5
  local area = inset(s.visible, half_gap)
  local frames = (layouts[ws.layout] or layouts.stack).arrange(ws, ids, area)
  if ws.zoomed and ids[ws.zoomed] then frames[ws.zoomed] = area end
  for id, r in pairs(frames) do
    frames[id] = inset(r, half_gap)
  end
  return frames, area, ids
end

local function same_xywh(a, rx, ry, rw, rh)
  return abs(a.x - rx) < 1 and abs(a.y - ry) < 1 and abs(a.w - rw) < 1 and abs(a.h - rh) < 1
end

local function bsp_place(n, vis, x, y, w, h, ids, only, half_gap, gap)
  if not n then return end
  if n.id then
    local id = n.id
    if only and id ~= only then return end
    local rx, ry, rw, rh = x + half_gap, y + half_gap, w - gap, h - gap
    local win = ids[id]
    local placed = win and win.home and same_xywh(win.frame, rx, ry, rw, rh) and same_xywh(win.home, rx, ry, rw, rh)
    if not placed then set_frame_xywh(id, rx, ry, rw, rh) end
    return
  end
  local m = vis[n]
  if not m then return end
  if m == 1 then
    bsp_place(n.a, vis, x, y, w, h, ids, only, half_gap, gap)
    return
  elseif m == 2 then
    bsp_place(n.b, vis, x, y, w, h, ids, only, half_gap, gap)
    return
  end
  if n.dir == "h" then
    local sw = w * n.ratio
    bsp_place(n.a, vis, x, y, sw, h, ids, only, half_gap, gap)
    bsp_place(n.b, vis, x + sw, y, w - sw, h, ids, only, half_gap, gap)
  else
    local sh = h * n.ratio
    bsp_place(n.a, vis, x, y, w, sh, ids, only, half_gap, gap)
    bsp_place(n.b, vis, x, y + sh, w, h - sh, ids, only, half_gap, gap)
  end
end

local vis_buf = {}

-- Puts a Desktop's windows where its layout says; with `only`, just that
-- one. A window already there, and set there by ssg, is left alone; one you
-- resized into place is set anyway, so ssg records it as its home.
local function arrange(key, only, windows, screens, pre_ids, pre_screen, pre_count)
  local ws = S.spaces[key]
  if not ws then return end
  local s = pre_screen or screen_for(key, screens)
  if not s then return end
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
  local in_order = order_set(ws)
  for id in pairs(ids) do add_to_order(ws, id, in_order) end
  local layout = layouts[ws.layout] or layouts.stack
  local gap = opts.gap
  local half_gap = gap * 0.5
  local v = s.visible
  local ax, ay, aw, ah = v.x + half_gap, v.y + half_gap, v.w - gap, v.h - gap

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
      for id in pairs(ids) do
        if not in_tree[id] then
          bsp.add(ws, id, nil, area_tbl)
          in_tree[id] = true
        end
      end
      vis_hits = 0
      has_vis = ws.tree ~= nil and mark_visible(ws.tree, ids, vis_buf)
    end
    if has_vis then
      bsp_place(ws.tree, vis_buf, ax, ay, aw, ah, ids, only, half_gap, gap)
    end
    for k in pairs(vis_buf) do vis_buf[k] = nil end
    return
  elseif layout == builtin_stack and layout.arrange == builtin_stack_arrange then
    local rx, ry, rw, rh = v.x + gap, v.y + gap, v.w - 2 * gap, v.h - 2 * gap
    if only then
      local win = ids[only]
      if win then
        local placed = win.home and same_xywh(win.frame, rx, ry, rw, rh) and same_xywh(win.home, rx, ry, rw, rh)
        if not placed then set_frame_xywh(only, rx, ry, rw, rh) end
      end
    else
      for id, win in pairs(ids) do
        local placed = win.home and same_xywh(win.frame, rx, ry, rw, rh) and same_xywh(win.home, rx, ry, rw, rh)
        if not placed then set_frame_xywh(id, rx, ry, rw, rh) end
      end
    end
    return
  end

  local frames = layout.arrange(ws, ids, { x = ax, y = ay, w = aw, h = ah })
  if ws.zoomed and ids[ws.zoomed] then frames[ws.zoomed] = { x = ax, y = ay, w = aw, h = ah } end
  for id, r in pairs(frames) do
    local rx, ry, rw, rh = r.x + half_gap, r.y + half_gap, r.w - gap, r.h - gap
    local w = ids[id]
    local placed = w and w.home and same_xywh(w.frame, rx, ry, rw, rh) and same_xywh(w.home, rx, ry, rw, rh)
    if (not only or id == only) and not placed then set_frame_xywh(id, rx, ry, rw, rh) end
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
    local before = screen_by_id(s.id, previous)
    if before and bottom_released(before, s) then
      local key = key_for(s.space, s.id)
      local ws = S.spaces[key]
      windows = windows or ssg.windows()
      if ws and ws.layout == "bsp" then
        arrange(key, nil, windows, screens, nil, s)
        save()
      elseif (ws and ws.layout or opts.layout) == "stack" then
        for _, w in ipairs(windows) do
          if (w.space or 0) == (s.space or 0) and managed(w) and screen_of(w, screens) == s then
            restore_height(w, before.visible, s.visible)
          end
        end
      end
    end
  end
end

local function on_created(w)
  if not managed(w) then return end
  local screens = ssg.screens()
  local key = key_of(w, screens)
  local f = ssg.focused()
  local ws = join(key, w, f and f.id ~= w.id and f.id or nil, screens)
  if ws.layout == "stack" then
    arrange(key, w.id, nil, screens)  -- a new window fills the screen; the others stay
  else
    arrange(key, nil, nil, screens)
  end
  save()
end

local function on_closed(w)
  local wid = w.id
  S.floating[wid], S.unzoomed[wid] = nil, nil
  id_leaf[wid], id_comma[wid] = nil, nil
  local windows, screens
  -- Older saved layouts can have the same window on several displays.
  for key, ws in pairs(S.spaces) do
    if leave(ws, wid) and ws.layout ~= "stack" then
      screens = screens or ssg.screens()
      windows = windows or ssg.windows()
      arrange(key, nil, windows, screens)
    end
  end
  save()
end

-- Minimized or restored, full screen, hidden, or moved to another Desktop.
local function on_state(w)
  local screens = ssg.screens()
  local old = holder(w.id)
  local key = key_of(w, screens)
  if managed(w) and old ~= key then
    join(key, w, nil, screens)
  end
  local keys = { key }
  if old and old ~= key then keys[2] = old end
  local windows
  for i = 1, #keys do
    local k = keys[i]
    if S.spaces[k] and S.spaces[k].layout ~= "stack" then
      windows = windows or ssg.windows()
      arrange(k, nil, windows, screens)
    end
  end
  save()
end

-- You let go of a window you dragged or resized.
local function on_changed(w)
  if not managed(w) then return end
  local screens = ssg.screens()
  local key = key_of(w, screens)
  local ws = S.spaces[key]
  if not ws or ws.layout == "stack" then
    if opts.snap_back and w.home then set_frame(w.id, w.home) end
    return
  end
  local windows = ssg.windows()
  local s = screen_for(key, screens)
  local frames, area, ids = compute(key, windows, screens, nil, s)
  if not frames or not area or not ids or not frames[w.id] then return end
  local target = frames[w.id]
  -- Where the window really was: an app may have clamped it to a size of its
  -- own (a minimum, or whole terminal cells), and that is not a resize.
  local before = w.home or target
  local resized = abs(w.frame.w - before.w) > 2 or abs(w.frame.h - before.h) > 2
  if resized then
    layouts[ws.layout].resize(ws, w.id, before, w.frame, area, ids)
  else
    -- Dropped on another window's tile: trade places.
    local p = ssg.pointer()
    for id, r in pairs(frames) do
      if id ~= w.id and contains(r, p.x, p.y) then
        local a, b = index_of(ws.order, w.id), index_of(ws.order, id)
        if a and b then ws.order[a], ws.order[b] = ws.order[b], ws.order[a] end
        layouts[ws.layout].swap(ws, w.id, id)
        break
      end
    end
  end
  arrange(key, nil, windows, screens, ids, s)
  save()
end

-- Setup and actions ---------------------------------------------------------

---@param options? ssg.tile.Options
---@return ssg.tile
function M.setup(options)
  for k, v in pairs(options or {}) do opts[k] = v end
  if not layouts[opts.layout] then error("ssg.tile: no layout '" .. tostring(opts.layout) .. "'", 2) end
  float_apps = {}
  for _, app in ipairs(opts.float) do float_apps[app] = true end
  restore()
  ssg.on("window.created", on_created)
  ssg.on("window.closed", on_closed)
  ssg.on("window.state", on_state)
  ssg.on("window.changed", on_changed)
  local screens = ssg.screens()
  ssg.on("screen.changed", function()
    local previous = screens
    screens = ssg.screens()
    on_screen_changed(previous, screens)
  end)
  return M
end

-- The layout of the Desktop you are on: "stack" or "bsp".
---@return ssg.tile.Name
function M.layout_of()
  local key = current_key(ssg.focused(), ssg.screens())
  return key and (S.spaces[key] or {}).layout or opts.layout
end

-- Gives the Desktop you are on a layout, and lays its windows out.
---@param name ssg.tile.Name
function M.layout(name)
  if not layouts[name] then error("ssg.tile: no layout '" .. tostring(name) .. "'", 2) end
  local screens = ssg.screens()
  local key = current_key(ssg.focused(), screens)
  if not key then return end
  local ws = space(key)
  ws.layout, ws.zoomed, ws.tree = name, nil, nil
  if custom_tree then custom_tree[ws] = nil end
  if name ~= "bsp" and name ~= "stack" then mark_custom_ws(ws) end
  local s = screen_for(key, screens)
  local windows = ssg.windows()
  local ids, id_count = present(key, windows, screens)
  local in_order = order_set(ws)
  for id in pairs(ids) do add_to_order(ws, id, in_order) end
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
  local list = {}
  local ord = ws.order
  for i = 1, #ord do
    local id = ord[i]
    if ids[id] then list[#list + 1] = id end
  end
  if #list == 0 then return end
  local i = (w and index_of(list, w.id)) or 0
  local next_id = list[((i - 1 + (dir or 1)) % #list) + 1]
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
  local horiz = (dir == "left" or dir == "right")
  for i = 1, #windows do
    local o = windows[i]
    if o.id ~= w.id and (o.space or 0) == w_sp and managed(o) and screen_id_of(o, screens) == w_sid then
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

-- Focuses the window beside the focused one, in a direction. In stack every
-- window fills the screen, so none is beside another: it cycles instead,
-- right and down to the next, left and up to the previous.
---@param dir ssg.tile.Dir
function M.focus(dir)
  local screens = ssg.screens()
  local w = ssg.focused()
  local wkey = w and key_of(w, screens) or nil
  local o = w and neighbor(dir, w, nil, screens, wkey) or nil
  if o then
    focus_arg.id = o.id
    ssg.run("window.focus", focus_arg)
  else
    local key = wkey or current_key(nil, screens)
    local layout = key and (S.spaces[key] or {}).layout or opts.layout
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
  local s = screen_of(w)
  if not s then return end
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
  local o = neighbor(dir, w, windows, screens, key)
  if not o then return end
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
  if managed(w) and ws and ws.layout ~= "stack" then
    ws.zoomed = ws.zoomed ~= w.id and w.id or nil
    arrange(key, nil, nil, screens)
  else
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
  local screens = ssg.screens()
  local key = key_of(w, screens)
  if S.floating[w.id] then
    S.floating[w.id] = nil
    join(key, w, nil, screens)
    local ws = S.spaces[key]
    if ws.layout == "stack" then
      if w.home then set_frame(w.id, w.home) end
    else
      arrange(key, nil, nil, screens)
    end
  else
    S.floating[w.id] = true
    local old, ws = holder(w.id)
    if old and ws then
      leave(ws, w.id)
      if ws.layout ~= "stack" then arrange(old, nil, nil, screens) end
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
  layouts[ws.layout].grow(ws, w.id, delta or opts.step, ids)
  arrange(key, nil, windows, screens, ids, nil, id_count)
  save()
end

-- Evens out every split on the Desktop you are on.
function M.balance()
  local screens = ssg.screens()
  local key = current_key(ssg.focused(), screens)
  local ws = key and S.spaces[key]
  if not ws then return end
  local function even(n)
    if n and not n.id then
      n.ratio = 0.5
      even(n.a)
      even(n.b)
    end
  end
  even(ws.tree)
  arrange(key, nil, nil, screens)
  save()
end

return M
