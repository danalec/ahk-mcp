#Requires AutoHotkey v2.0
#SingleInstance Force
#Include KeyManager.ahk

; Example multi-layer setup demonstrating conflict-free profiles, leader chords,
; clean hook toggling, and LIFO hook priority reclamation.

km := KeyManager("default", "warn")
km.DefineLayer("dev", (*) => WinActive("ahk_exe Code.exe"))
km.DefineLayer("nav")

; Global master controls (#SuspendExempt via Option S + static block below)
km.BindMasterToggle("^!F12")
km.Bind("^!1", (*) => km.SetLayer("default"), "global", Map("description", "Default layer"))
km.Bind("^!2", (*) => km.SetLayer("dev"), "global", Map("description", "Dev layer"))
km.Bind("^!3", (*) => km.SetLayer("nav"), "global", Map("description", "Nav layer"))
km.Bind("^!h", (*) => km.SetHookEnabled(!km.HookEnabled, true), "global", Map("description", "Toggle Keyboard Hook"))
km.Bind("^!r", (*) => km.ReclaimHookPriority(), "global", Map("description", "Reclaim LIFO Hook Priority"))

; Layer-specific bindings (never conflict across layers)
km.Bind("$F5", (*) => Send("^+{F5}"), "dev", Map("description", "Restart debug in VS Code"))
km.Bind("$j", (*) => Send("{Down}"), "nav", Map("description", "Vim Down"))
km.Bind("$k", (*) => Send("{Up}"), "nav", Map("description", "Vim Up"))

; Non-blocking leader chord (InputHook active only for 1.5s after Alt+Space)
km.BindLeader("!Space", Map(
    "r", (*) => Reload(),
    "l", (*) => km.CycleLayer(),
    "k", (*) => ToolTip(km.ExportStateJson())
), 1500, "global")

#SuspendExempt
^!Pause::km.SuspendAll(-1)
#SuspendExempt False
