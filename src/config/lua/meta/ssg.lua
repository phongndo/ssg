---@meta
-- Types for lua-language-server: the `ssg` table a config sees. ssg itself
-- never loads this file; src/config/config.cpp is what defines the table.

---@class ssg.Rect
---@field x number
---@field y number
---@field w number
---@field h number

---@class ssg.App
---@field bundle_id string
---@field path string
---@field pid integer

---@class ssg.SummonTarget
---@field bundle_id string
---@field path? string
---@field launch? boolean false: never launch it, only bring it forward

---@class ssg.Window
---@field id integer macOS's window number, stable for the window's life
---@field pid integer
---@field app? string its app's bundle id
---@field title string
---@field frame ssg.Rect points, from the main display's top left, y down
---@field home? ssg.Rect where ssg last put it, or where it was first seen
---@field space integer its Desktop, or 0 if none, every one, or unknown
---@field standard boolean an ordinary window: not a dialog, panel or sheet
---@field minimized boolean
---@field fullscreen boolean
---@field focused boolean its app's focused window
---@field hidden boolean its app is hidden (Cmd-H)

---@class ssg.Screen
---@field id integer CGDirectDisplayID
---@field name string
---@field frame ssg.Rect the whole display
---@field visible ssg.Rect without the menu bar and the Dock
---@field space integer the Desktop it shows, or 0 if unknown

---@class ssg.Point
---@field x number
---@field y number

---@alias ssg.Method
---| "summon"         # app=<bundle id> [launch=false]
---| "focus.previous" # back to the app in front before this one
---| "window.focus"   # id=<window id>
---| "window.frame"   # id= x= y= w= h=
---| "wait.front"     # app=<bundle id> [timeout_ms=2000]
---| "store.set"      # key= value= (empty removes)

---@alias ssg.Event
---| "window.created" # a window opened while ssg runs
---| "window.closed"  # a window closed or its app quit; passed as last seen
---| "window.state"   # minimized or restored, full screen, Desktop, hidden
---| "window.changed" # you moved or resized it with the mouse and let go

---@class ssg
ssg = {}

---The version of the running ssg.
---@type string
ssg.version = ""

---Binds a key, such as "alt-shift-h", to a command or a Lua function.
---@param chord string
---@param action ssg.Method|fun()
---@param params? table the command's parameters
function ssg.bind(chord, action, params) end

---Window hooks receive a window. The screen hook reads ssg.screens().
---@overload fun(event: "screen.changed", fn: fun())
---@param event ssg.Event
---@param fn fun(w: ssg.Window)
function ssg.on(event, fn) end

---Brings an app to the front with a window showing, launching it if needed.
---@param app string|ssg.App|ssg.SummonTarget a bundle id, or an app from ssg.front() or ssg.apps()
function ssg.summon(app) end

---Runs any command a key can run.
---@param method ssg.Method
---@param params? table
function ssg.run(method, params) end

---The app in front, or nil.
---@return ssg.App?
function ssg.front() end

---The running apps, most recently active first.
---@return ssg.App[]
function ssg.apps() end

---The windows on screen, the most recently active app's first.
---@return ssg.Window[]
function ssg.windows() end

---The front app's focused window, or nil.
---@return ssg.Window?
function ssg.focused() end

---The displays, the main one first.
---@return ssg.Screen[]
function ssg.screens() end

---Where the left mouse button last came up.
---@return ssg.Point
function ssg.pointer() end

---The string kept under `key` with store.set, or nil.
---@param key string
---@return string?
function ssg.store(key) end
