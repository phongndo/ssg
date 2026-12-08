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
-- press a key, or when you let go of a drag. The layouts are kept with
-- store.set, so `ssg reload` keeps them; restarting ssg starts afresh.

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

-- Saving --------------------------------------------------------------------

local function encode(v, out)
  local t = type(v)
  if t == "number" then
    out[#out + 1] = string.format("%.17g", v)
  elseif t == "string" then
    out[#out + 1] = string.format("%q", v)
  elseif t == "boolean" then
    out[#out + 1] = tostring(v)
  elseif t == "table" then
    out[#out + 1] = "{"
    for k, x in pairs(v) do
      out[#out + 1] = "["
      encode(k, out)
      out[#out + 1] = "]="
      encode(x, out)
      out[#out + 1] = ","
    end
    out[#out + 1] = "}"
  end
end

local function save()
  local out = {}
  encode(S, out)
  ssg.run("store.set", { key = STORE, value = table.concat(out) })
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
  return r.x + r.w / 2, r.y + r.h / 2
end

-- The display holding a window's center, else the main one.
local function screen_of(w)
  local screens = ssg.screens()
  local cx, cy = center(w.frame)
  for _, s in ipairs(screens) do
    if contains(s.frame, cx, cy) then return s end
  end
  return screens[1]
end

-- Rounds the edges, not the sizes, so neighbors never overlap by a point.
local function set_frame(id, r)
  local function round(v) return math.floor(v + 0.5) end
  local x, y = round(r.x), round(r.y)
  ssg.run("window.frame", { id = id, x = x, y = y, w = round(r.x + r.w) - x, h = round(r.y + r.h) - y })
end

-- Desktops ------------------------------------------------------------------

-- Each Desktop on each display has its layout: "d<desktop>:<display>". With
-- "Displays have separate Spaces" off, one Desktop spans every display, and
-- each display still lays out its own windows. A window on every Desktop, or
-- a Mac where ssg cannot tell Desktops apart, has its display's: "s<display>".
local function key_for(space, screen_id)
  if space and space ~= 0 then return "d" .. space .. ":" .. screen_id end
  return "s" .. screen_id
end

local function key_of(w)
  local s = screen_of(w)
  return key_for(w.space, s and s.id or 0)
end

local function screen_for(key)
  local id = tonumber(key:match(":(%d+)$") or key:match("^s(%d+)$"))
  for _, s in ipairs(ssg.screens()) do
    if s.id == id then return s end
  end
  return nil
end

-- The Desktop the focused window is on, else the main display's.
local function current_key()
  local w = ssg.focused()
  if w then return key_of(w) end
  local s = ssg.screens()[1]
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
  for i, x in ipairs(list) do
    if x == id then return i end
  end
  return nil
end

-- The managed windows on screen on a Desktop, by id.
local function present(key)
  local out = {}
  for _, w in ipairs(ssg.windows()) do
    if managed(w) and key_of(w) == key then out[w.id] = w end
  end
  return out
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
  arrange = function(ws, ids, area)
    local out = {}
    for id in pairs(ids) do out[id] = area end
    return out
  end,
  swap = function() end,
  grow = function() end,
  resize = function() end,
}

-- bsp: a binary tree. A leaf is { id = n }; a split is
-- { dir = "h" (side by side) or "v" (one above the other), ratio, a, b }.
local bsp = {}

local function leaf_ids(n, out)
  if not n then return out end
  if n.id then
    out[#out + 1] = n.id
  else
    leaf_ids(n.a, out)
    leaf_ids(n.b, out)
  end
  return out
end

-- The tree without the leaves not in `keep`; splits are copied, with `src`
-- pointing at the original.
local function prune(n, keep)
  if not n then return nil end
  if n.id then return keep[n.id] and n or nil end
  local a, b = prune(n.a, keep), prune(n.b, keep)
  if a and b then return { dir = n.dir, ratio = n.ratio, a = a, b = b, src = n.src or n } end
  return a or b
end

local function split_rect(n, r)
  if n.dir == "h" then
    local w = r.w * n.ratio
    return { x = r.x, y = r.y, w = w, h = r.h }, { x = r.x + w, y = r.y, w = r.w - w, h = r.h }
  end
  local h = r.h * n.ratio
  return { x = r.x, y = r.y, w = r.w, h = h }, { x = r.x, y = r.y + h, w = r.w, h = r.h - h }
end

-- Frames for every leaf, and rects for every node (by original node).
local function bsp_rects(n, r, frames, rects)
  if not n then return end
  rects[n.src or n] = r
  if n.id then
    frames[n.id] = r
    return
  end
  local ra, rb = split_rect(n, r)
  bsp_rects(n.a, ra, frames, rects)
  bsp_rects(n.b, rb, frames, rects)
end

-- The path from the root to the leaf holding id: { {node, "a" or "b"}, ... }.
local function path_to(n, id, path)
  path = path or {}
  if not n then return nil end
  if n.id then return n.id == id and path or nil end
  for _, side in ipairs({ "a", "b" }) do
    path[#path + 1] = { n, side }
    if path_to(n[side], id, path) then return path end
    path[#path] = nil
  end
  return nil
end

local function find_leaf(n, id)
  if not n then return nil end
  if n.id then return n.id == id and n or nil end
  return find_leaf(n.a, id) or find_leaf(n.b, id)
end

bsp.add = function(ws, id, near, area)
  if not ws.tree then
    ws.tree = { id = id }
    return
  end
  if find_leaf(ws.tree, id) then return end
  local frames = {}
  bsp_rects(ws.tree, area, frames, {})
  -- Split the tile of the window it opens by, else the largest tile.
  local target = near and find_leaf(ws.tree, near)
  if not target then
    local best = -1
    for leaf_id, r in pairs(frames) do
      if r.w * r.h > best then
        best = r.w * r.h
        target = find_leaf(ws.tree, leaf_id)
      end
    end
  end
  if not target then return end
  local r = frames[target.id] or area
  target.dir = r.w >= r.h and "h" or "v"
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
  -- Windows that joined while this Desktop used another layout.
  for id in pairs(ids) do
    if not find_leaf(ws.tree, id) then bsp.add(ws, id, nil, area) end
  end
  bsp_rects(prune(ws.tree, ids), area, frames, {})
  return frames
end

bsp.swap = function(ws, a, b)
  local la, lb = find_leaf(ws.tree, a), find_leaf(ws.tree, b)
  if la and lb then la.id, lb.id = b, a end
end

local function clamp(v)
  return math.max(0.1, math.min(0.9, v))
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
  bsp_rects(prune(ws.tree, ids), area, {}, rects)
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
  if math.abs((frame.x + frame.w) - (target.x + target.w)) > slack then move("h", "a", frame.x + frame.w + opts.gap / 2) end
  if math.abs(frame.x - target.x) > slack then move("h", "b", frame.x - opts.gap / 2) end
  if math.abs((frame.y + frame.h) - (target.y + target.h)) > slack then move("v", "a", frame.y + frame.h + opts.gap / 2) end
  if math.abs(frame.y - target.y) > slack then move("v", "b", frame.y - opts.gap / 2) end
end

layouts.bsp = bsp

M.layouts = layouts

-- Arranging -----------------------------------------------------------------

local function leave(ws, id)
  local i = index_of(ws.order, id)
  if not i then return false end
  table.remove(ws.order, i)
  local layout = layouts[ws.layout] or layouts.stack
  layout.remove(ws, id)
  if ws.zoomed == id then ws.zoomed = nil end
  return true
end

-- Moving between displays can keep the same Space and produce no window.state
-- hook. A window discovered by a layout or by cycle still has just one owner.
local function add_to_order(ws, id)
  if index_of(ws.order, id) then return false end
  for _, other in pairs(S.spaces) do
    if other ~= ws then leave(other, id) end
  end
  ws.order[#ws.order + 1] = id
  return true
end

-- The frames a Desktop's layout gives its windows on screen, the area, and
-- the windows; nothing if ssg does not know the Desktop or its display.
---@return table<integer, ssg.Rect>? frames
---@return ssg.Rect? area
---@return ssg.tile.Ids? ids
local function compute(key)
  local ws, s = S.spaces[key], screen_for(key)
  if not ws or not s then return nil end
  local ids = present(key)
  for id in pairs(ids) do add_to_order(ws, id) end
  local area = inset(s.visible, opts.gap / 2)
  local frames = (layouts[ws.layout] or layouts.stack).arrange(ws, ids, area)
  if ws.zoomed and ids[ws.zoomed] then frames[ws.zoomed] = area end
  for id, r in pairs(frames) do frames[id] = inset(r, opts.gap / 2) end
  return frames, area, ids
end

local function same(a, b)
  return math.abs(a.x - b.x) < 1 and math.abs(a.y - b.y) < 1 and math.abs(a.w - b.w) < 1 and math.abs(a.h - b.h) < 1
end

-- Puts a Desktop's windows where its layout says; with `only`, just that
-- one. A window already there, and set there by ssg, is left alone; one you
-- resized into place is set anyway, so ssg records it as its home.
local function arrange(key, only)
  local frames, _, ids = compute(key)
  if not frames or not ids then return end
  for id, r in pairs(frames) do
    local w = ids[id]
    local placed = w and w.home and same(w.frame, r) and same(w.home, r)
    if (not only or id == only) and not placed then set_frame(id, r) end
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

local function join(key, w, near)
  local ws = space(key)
  if not add_to_order(ws, w.id) then return ws end
  local s = screen_for(key) or screen_of(w)
  if s then (layouts[ws.layout] or layouts.stack).add(ws, w.id, near, inset(s.visible, opts.gap / 2)) end
  return ws
end

-- Hooks ---------------------------------------------------------------------

local function on_created(w)
  if not managed(w) then return end
  local key = key_of(w)
  local f = ssg.focused()
  local ws = join(key, w, f and f.id ~= w.id and f.id or nil)
  if ws.layout == "stack" then
    arrange(key, w.id)  -- a new window fills the screen; the others stay
  else
    arrange(key)
  end
  save()
end

local function on_closed(w)
  S.floating[w.id], S.unzoomed[w.id] = nil, nil
  -- Older saved layouts can have the same window on several displays.
  for key, ws in pairs(S.spaces) do
    if leave(ws, w.id) and ws.layout ~= "stack" then arrange(key) end
  end
  save()
end

-- Minimized or restored, full screen, hidden, or moved to another Desktop.
local function on_state(w)
  local old = holder(w.id)
  local key = key_of(w)
  if managed(w) and old ~= key then
    join(key, w, nil)
  end
  local keys = { key }
  if old and old ~= key then keys[2] = old end
  for _, k in ipairs(keys) do
    if S.spaces[k] and S.spaces[k].layout ~= "stack" then arrange(k) end
  end
  save()
end

-- You let go of a window you dragged or resized.
local function on_changed(w)
  if not managed(w) then return end
  local key = key_of(w)
  local ws = S.spaces[key]
  if not ws or ws.layout == "stack" then
    if opts.snap_back and w.home then set_frame(w.id, w.home) end
    return
  end
  local frames, area, ids = compute(key)
  if not frames or not area or not ids or not frames[w.id] then return end
  local target = frames[w.id]
  -- Where the window really was: an app may have clamped it to a size of its
  -- own (a minimum, or whole terminal cells), and that is not a resize.
  local before = w.home or target
  local resized = math.abs(w.frame.w - before.w) > 2 or math.abs(w.frame.h - before.h) > 2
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
  arrange(key)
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
  return M
end

-- The layout of the Desktop you are on: "stack" or "bsp".
---@return ssg.tile.Name
function M.layout_of()
  local key = current_key()
  return key and (S.spaces[key] or {}).layout or opts.layout
end

-- Gives the Desktop you are on a layout, and lays its windows out.
---@param name ssg.tile.Name
function M.layout(name)
  if not layouts[name] then error("ssg.tile: no layout '" .. tostring(name) .. "'", 2) end
  local key = current_key()
  if not key then return end
  local ws = space(key)
  ws.layout, ws.zoomed, ws.tree = name, nil, nil
  local s = screen_for(key)
  local ids = present(key)
  for id in pairs(ids) do add_to_order(ws, id) end
  if name == "bsp" and s then
    local area = inset(s.visible, opts.gap / 2)
    for _, id in ipairs(ws.order) do
      if ids[id] then bsp.add(ws, id, nil, area) end
    end
  end
  arrange(key)
  save()
end

-- The next window on this Desktop, in layout order (dir 1 or -1).
---@param dir 1|-1
function M.cycle(dir)
  local w = ssg.focused()
  local key = current_key()
  if not key then return end
  local ws = space(key)
  local ids = present(key)
  -- Windows open before ssg started, or before this Desktop had a layout,
  -- join the order as they appear in ssg.windows().
  local changed = false
  for _, o in ipairs(ssg.windows()) do
    if ids[o.id] and add_to_order(ws, o.id) then changed = true end
  end
  local list = {}
  for _, id in ipairs(ws.order) do
    if ids[id] then list[#list + 1] = id end
  end
  if #list == 0 then return end
  local i = (w and index_of(list, w.id)) or 0
  local next_id = list[((i - 1 + (dir or 1)) % #list) + 1]
  ssg.run("window.focus", { id = next_id })
  if changed then save() end
end

-- The window beside the focused one, in a direction: "left", "right", "up"
-- or "down"; nil if there is none.
local function neighbor(dir)
  local w = ssg.focused()
  if not w then return nil end
  local cx, cy = center(w.frame)
  local best, best_d
  for _, o in ipairs(ssg.windows()) do
    if o.id ~= w.id and managed(o) and key_of(o) == key_of(w) then
      local ox, oy = center(o.frame)
      local dx, dy = ox - cx, oy - cy
      local ahead = (dir == "left" and dx < -1) or (dir == "right" and dx > 1) or (dir == "up" and dy < -1)
        or (dir == "down" and dy > 1)
      if ahead then
        local along = (dir == "left" or dir == "right") and math.abs(dx) or math.abs(dy)
        local across = (dir == "left" or dir == "right") and math.abs(dy) or math.abs(dx)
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
  local o = neighbor(dir)
  if o then
    ssg.run("window.focus", { id = o.id })
  elseif M.layout_of() == "stack" then
    M.cycle((dir == "right" or dir == "down") and 1 or -1)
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
  local area = inset(s.visible, opts.gap / 2)
  set_frame(w.id, inset({ x = area.x + fx * area.w, y = area.y + fy * area.h, w = fw * area.w, h = fh * area.h },
    opts.gap / 2))
  save()
end

-- In stack, snaps the focused window to that half of the screen; in bsp,
-- swaps it with the window on that side.
local halves = { left = { 0, 0, 0.5, 1 }, right = { 0.5, 0, 0.5, 1 }, up = { 0, 0, 1, 0.5 }, down = { 0, 0.5, 1, 0.5 } }
---@param dir ssg.tile.Dir
function M.move(dir)
  local w = ssg.focused()
  if not w then return end
  local key = key_of(w)
  local ws = S.spaces[key]
  if not managed(w) or not ws or ws.layout == "stack" then
    M.snap(table.unpack(halves[dir]))
    return
  end
  local o = neighbor(dir)
  if not o then return end
  local a, b = index_of(ws.order, w.id), index_of(ws.order, o.id)
  if a and b then ws.order[a], ws.order[b] = ws.order[b], ws.order[a] end
  layouts[ws.layout].swap(ws, w.id, o.id)
  arrange(key)
  save()
end

-- Fills the screen with the focused window, and again puts it back.
function M.zoom()
  local w = ssg.focused()
  if not w then return end
  local key = key_of(w)
  local ws = S.spaces[key]
  if managed(w) and ws and ws.layout ~= "stack" then
    ws.zoomed = ws.zoomed ~= w.id and w.id or nil
    arrange(key)
  else
    local before = S.unzoomed[w.id]
    if before then
      S.unzoomed[w.id] = nil
      set_frame(w.id, before)
    else
      S.unzoomed[w.id] = w.frame
      local s = screen_of(w)
      if s then set_frame(w.id, inset(s.visible, opts.gap)) end
    end
  end
  save()
end

-- Floats the focused window, out of its layout; again puts it back.
function M.float()
  local w = ssg.focused()
  if not w then return end
  local key = key_of(w)
  if S.floating[w.id] then
    S.floating[w.id] = nil
    join(key, w, nil)
    local ws = S.spaces[key]
    if ws.layout == "stack" then
      if w.home then set_frame(w.id, w.home) end
    else
      arrange(key)
    end
  else
    S.floating[w.id] = true
    local old, ws = holder(w.id)
    if old and ws then
      leave(ws, w.id)
      if ws.layout ~= "stack" then arrange(old) end
    end
  end
  save()
end

-- Grows the focused window's share by `delta` (opts.step if not given).
---@param delta? number
function M.grow(delta)
  local w = ssg.focused()
  if not w or not managed(w) then return end
  local key = key_of(w)
  local ws = S.spaces[key]
  if not ws or ws.layout == "stack" then return end
  layouts[ws.layout].grow(ws, w.id, delta or opts.step, present(key))
  arrange(key)
  save()
end

-- Evens out every split on the Desktop you are on.
function M.balance()
  local key = current_key()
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
  arrange(key)
  save()
end

return M
