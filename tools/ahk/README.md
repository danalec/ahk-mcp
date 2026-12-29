# KeyManager (AutoHotkey v2)

Modular library for managing keybinding layers, detecting hotkey/wildcard/global conflicts, toggling or reclaiming `WH_KEYBOARD_LL` priority, and using `InputHook` leader chords without permanently holding global hotkeys.

## Usage
```ahk
#Include KeyManager.ahk

km := KeyManager("default", "warn")
km.DefineLayer("dev", (*) => WinActive("ahk_exe Code.exe"))
km.Bind("$F5", (*) => Send("^+{F5}"), "dev")
km.BindMasterToggle("^!F12")

; Toggle WH_KEYBOARD_LL cleanly (disables hook hotkeys + calls InstallKeybdHook(false))
km.SetHookEnabled(false)

; Reclaim top of Windows LIFO hook stack when another app intercepts keys
km.ReclaimHookPriority()
```

See [KeyManagerDemo.ahk](./KeyManagerDemo.ahk) for a runnable multi-layer example, and use MCP `key_history(action="conflicts", file="...")` to lint scripts statically.
