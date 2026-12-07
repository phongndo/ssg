-- ssg config: ~/.config/ssg/init.lua
--
-- App switching and snapping, in place of yabai + skhd. Alt-h/j/k/l stay
-- free for terminals. ssg leaves Spaces to macOS: for alt-1..0 to switch
-- Desktops, set them in System Settings > Keyboard > Keyboard Shortcuts >
-- Mission Control > "Switch to Desktop N".

-- Summon an app: bring it to the front with a window, or launch it.
local apps = {
  f = "net.imput.helium",
  s = "com.tinyspeck.slackmacgap",
  p = "com.spotify.client",
  m = "com.apple.MobileSMS",
  e = "com.apple.finder",
  i = "com.fastmail.mac.Fastmail",
  o = "md.obsidian",
  d = "com.hnc.Discord",
  r = "info.sioyek.sioyek",
  c = "com.openai.codex",
}
for key, app in pairs(apps) do
  ssg.bind("alt-" .. key, "summon", { app = app })
end

-- Back to the app that was in front before this one.
ssg.bind("alt-q", "focus.previous")

-- A mark, in Lua: alt-shift-m remembers the front app, alt-' summons it.
-- Keys can run any Lua function; ssg.front(), ssg.apps() and ssg.summon()
-- are the pieces to build with.
local mark
ssg.bind("alt-shift-m", function() mark = ssg.front() end)
ssg.bind("alt-quote", function()
  if mark then ssg.summon(mark) end
end)

-- Window management, in Lua: ssg.focused(), ssg.windows() and ssg.screens()
-- say where things are, and ssg.run("window.frame", ...) puts a window
-- anywhere. Each window has a home, where ssg last put it.
local gap = 10

-- Snap back: a window you drag or resize with the mouse goes home when you
-- let go, as with yabai. alt-shift-space floats a window so it stays where
-- you drag it; apps listed here always float.
local snap_back = true
local always_float = {
  ["com.apple.systempreferences"] = true,
}
local floating = {}  -- window id -> true

-- Drops entries for windows that have closed from a table keyed by id.
local function forget_closed(t)
  local open = {}
  for _, w in ipairs(ssg.windows()) do open[w.id] = true end
  for id in pairs(t) do
    if not open[id] then t[id] = nil end
  end
end

-- Whether ssg lays a window out: an ordinary window, not floating.
local function managed(w)
  return w.standard and not w.minimized and not w.fullscreen and not floating[w.id] and not always_float[w.app]
end

-- The screen a window is on: the one holding its center, else the main one.
local function screen_of(w)
  local cx, cy = w.frame.x + w.frame.w / 2, w.frame.y + w.frame.h / 2
  for _, s in ipairs(ssg.screens()) do
    local f = s.frame
    if cx >= f.x and cx < f.x + f.w and cy >= f.y and cy < f.y + f.h then return s end
  end
  return ssg.screens()[1]
end

local function set_frame(w, r)
  ssg.run("window.frame", { id = w.id, x = r.x, y = r.y, w = r.w, h = r.h })
end

-- Puts window `w` in a cell of its screen: fx, fy, fw, fh are fractions of
-- the area beside the menu bar and Dock, with `gap` points around each cell.
local function put(w, fx, fy, fw, fh)
  local v = screen_of(w).visible
  local aw, ah = v.w - gap, v.h - gap
  set_frame(w, {
    x = v.x + gap + fx * aw,
    y = v.y + gap + fy * ah,
    w = fw * aw - gap,
    h = fh * ah - gap,
  })
end

-- Zoom: alt-shift-f fills the screen, and again puts the window back.
local unzoomed = {}  -- window id -> its frame before filling the screen

local function snap(fx, fy, fw, fh)
  return function()
    local w = ssg.focused()
    if not w then return end
    unzoomed[w.id] = nil  -- snapped elsewhere: alt-shift-f fills again
    put(w, fx, fy, fw, fh)
  end
end
ssg.bind("alt-shift-h", snap(0, 0, 0.5, 1))   -- left half
ssg.bind("alt-shift-l", snap(0.5, 0, 0.5, 1)) -- right half
ssg.bind("alt-shift-k", snap(0, 0, 1, 0.5))   -- top half
ssg.bind("alt-shift-j", snap(0, 0.5, 1, 0.5)) -- bottom half

ssg.bind("alt-shift-f", function()
  local w = ssg.focused()
  if not w then return end
  local before = unzoomed[w.id]
  if before then
    unzoomed[w.id] = nil
    set_frame(w, before)
  else
    forget_closed(unzoomed)
    unzoomed[w.id] = w.frame
    put(w, 0, 0, 1, 1)
  end
end)

-- Float the focused window, or send a floating one home.
ssg.bind("alt-shift-space", function()
  local w = ssg.focused()
  if not w then return end
  if floating[w.id] then
    floating[w.id] = nil
    if w.home then set_frame(w, w.home) end
  else
    forget_closed(floating)
    floating[w.id] = true
  end
end)

-- Fill the screen with each window that opens, as yabai's stack layout did.
-- Dialogs, panels and sheets keep their own frames, and windows already open
-- when ssg starts stay where they are.
ssg.on("window.created", function(w)
  if managed(w) then put(w, 0, 0, 1, 1) end
end)

ssg.on("window.changed", function(w)
  if snap_back and managed(w) and w.home then set_frame(w, w.home) end
end)
