-- Copy beside init.lua, then bind with ssg.bind("alt-r", (require("reading"))).
-- Both apps must already have an ordinary window on the main Desktop.
-- Select again on every invocation, as macOS can reuse window numbers.
return function()
  local display = ssg.screens()[1]
  if not display then return end
  local v = display.visible
  local reader, notes
  for _, w in ipairs(ssg.windows()) do
    local cx, cy = w.frame.x + w.frame.w / 2, w.frame.y + w.frame.h / 2
    if w.standard and not w.minimized and not w.fullscreen and not w.hidden
      and (w.space == 0 or display.space == 0 or w.space == display.space)
      and cx >= v.x and cx < v.x + v.w and cy >= v.y and cy < v.y + v.h then
      if w.app == "com.apple.Preview" then reader = reader or w end
      if w.app == "com.apple.Notes" then notes = notes or w end
    end
  end
  if not reader or not notes then return end
  local split = math.floor(v.w * 0.6)
  ssg.plan()
    :frame(reader, { x = v.x, y = v.y, w = split, h = v.h })
    :frame(notes, { x = v.x + split, y = v.y, w = v.w - split, h = v.h })
    :focus(notes)
    :apply()
end
