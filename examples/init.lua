-- ssg config: ~/.config/ssg/init.lua
--
-- The app-switching part of a yabai + skhd setup, moved to ssg. Alt-h/j/k/l
-- stay free for terminals, and alt-1..9 stay with macOS's "Switch to
-- Desktop N" shortcuts: ssg leaves Spaces to macOS.

-- Summon an app: bring it to the front, or launch it.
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
