#Requires AutoHotkey v2.0

; Clean-room Keybinding, Layer, Conflict-Detection & KeyHook Manager for AutoHotkey v2.
; Works standalone in any v2 script and pairs directly with ahk-mcp's `key_history` debugger.

class KeyManager {
    ActiveLayer := "default"
    HookEnabled := true
    RegisterOsHotkeys := true
    DefaultConflictPolicy := "warn" ; warn | error | override | passthrough
    OnConflict := ""
    Layers := Map()
    LayerOrder := []
    Bindings := []
    Conflicts := []
    ReclaimCount := 0
    _LeaderActive := false

    __New(defaultLayer := "default", conflictPolicy := "warn", registerOsHotkeys := true) {
        this.ActiveLayer := defaultLayer
        this.DefaultConflictPolicy := conflictPolicy
        this.RegisterOsHotkeys := registerOsHotkeys
        this.DefineLayer("global")
        if (defaultLayer != "global")
            this.DefineLayer(defaultLayer)
    }

    DefineLayer(name, predicate := "") {
        key := StrLower(Trim(name))
        if (key = "")
            throw ValueError("Layer name cannot be empty")
        condFn := ""
        if (key = "global") {
            if (predicate) {
                pred := predicate
                condFn := (*) => pred.Call()
            }
        } else if (predicate) {
            pred := predicate
            condFn := (*) => (this.ActiveLayer = key && pred.Call())
        } else {
            condFn := (*) => (this.ActiveLayer = key)
        }
        if !this.Layers.Has(key) {
            this.Layers[key] := Map("name", name, "predicate", predicate, "condFn", condFn)
            this.LayerOrder.Push(key)
        } else {
            this.Layers[key]["predicate"] := predicate
            this.Layers[key]["condFn"] := condFn
        }
        return this
    }

    GetLayer() {
        return this.ActiveLayer
    }

    SetLayer(name) {
        key := StrLower(Trim(name))
        if !this.Layers.Has(key)
            this.DefineLayer(name)
        prev := this.ActiveLayer
        this.ActiveLayer := key
        if (this.RegisterOsHotkeys)
            this._RefreshOsBindings()
        return prev
    }

    CycleLayer(order := "") {
        list := (order is Array && order.Length > 0) ? order : this._SelectableLayers()
        if (list.Length = 0)
            return this.ActiveLayer
        cur := StrLower(this.ActiveLayer)
        idx := 0
        for i, lyr in list {
            if (StrLower(lyr) = cur) {
                idx := i
                break
            }
        }
        nxt := (idx >= list.Length || idx = 0) ? list[1] : list[idx + 1]
        this.SetLayer(nxt)
        return this.ActiveLayer
    }

    ; Binds `keySpec` in `layer` with duplicate/wildcard/global conflict detection.
    Bind(keySpec, callback, layer := "default", opts := "") {
        lyrKey := StrLower(Trim(layer))
        if !this.Layers.Has(lyrKey)
            this.DefineLayer(layer)

        policy := this.DefaultConflictPolicy
        desc := ""
        forceHook := false
        suspendExempt := false
        if (opts is Map) {
            if opts.Has("conflictPolicy")
                policy := opts["conflictPolicy"]
            if opts.Has("description")
                desc := opts["description"]
            if opts.Has("forceHook")
                forceHook := !!opts["forceHook"]
            if opts.Has("suspendExempt")
                suspendExempt := !!opts["suspendExempt"]
        }

        norm := KeyManager.NormalizeKey(keySpec)
        effective := norm["spec"]
        passthrough := norm["passthrough"]
        if (forceHook && !norm["hasHookPrefix"] && !passthrough && !norm["wildcard"])
            effective := "$" . effective

        detected := this._FindConflicts(norm, lyrKey)
        if (detected.Length > 0) {
            for _, c in detected
                this.Conflicts.Push(c)
            if (this.OnConflict)
                this.OnConflict.Call(detected)

            if (policy = "error") {
                throw ValueError("Hotkey conflict on '" . norm["normalized"] . "' in layer '" . lyrKey . "': " . detected[1]["type"])
            } else if (policy = "override") {
                for _, c in detected {
                    if (c["type"] = "duplicate" && c.Has("existingIndex"))
                        this._DisableBindingAt(c["existingIndex"])
                }
            } else if (policy = "passthrough" && !passthrough) {
                passthrough := true
                if (SubStr(effective, 1, 1) = "$")
                    effective := "$~" . SubStr(effective, 2)
                else
                    effective := "~" . effective
            }
        }

        entry := Map(
            "raw", keySpec,
            "effective", effective,
            "normalized", norm["normalized"],
            "baseKey", norm["baseKey"],
            "modifiers", norm["modifiers"],
            "layer", lyrKey,
            "callback", callback,
            "description", desc,
            "enabled", true,
            "registered", false,
            "passthrough", passthrough,
            "wildcard", norm["wildcard"],
            "isUp", norm["isUp"],
            "usesHook", forceHook || norm["hasHookPrefix"] || passthrough || norm["wildcard"] || (lyrKey != "global"),
            "suspendExempt", suspendExempt
        )
        this.Bindings.Push(entry)

        if (this.RegisterOsHotkeys)
            this._ApplyOsBinding(entry, true)

        return entry
    }

    Unbind(keySpec, layer := "default") {
        lyrKey := StrLower(Trim(layer))
        norm := KeyManager.NormalizeKey(keySpec)
        removed := 0
        i := this.Bindings.Length
        while (i >= 1) {
            b := this.Bindings[i]
            if (b["layer"] = lyrKey && b["normalized"] = norm["normalized"]) {
                if (this.RegisterOsHotkeys)
                    this._ApplyOsBinding(b, false)
                this.Bindings.RemoveAt(i)
                removed += 1
            }
            i -= 1
        }
        return removed
    }

    Enable(keySpec, layer := "default") {
        return this._SetEnabled(keySpec, layer, true)
    }

    Disable(keySpec, layer := "default") {
        return this._SetEnabled(keySpec, layer, false)
    }

    Toggle(keySpec, layer := "default") {
        lyrKey := StrLower(Trim(layer))
        norm := KeyManager.NormalizeKey(keySpec)
        for _, b in this.Bindings {
            if (b["layer"] = lyrKey && b["normalized"] = norm["normalized"]) {
                b["enabled"] := !b["enabled"]
                if (this.RegisterOsHotkeys)
                    this._ApplyOsBinding(b, b["enabled"])
                return b["enabled"]
            }
        }
        return false
    }

    ; Cleanly turns off hook hotkeys and releases InstallKeybdHook(false), or restores on top of LIFO stack.
    SetHookEnabled(enabled, reclaimPriority := false) {
        this.HookEnabled := !!enabled
        if (!this.HookEnabled) {
            for _, b in this.Bindings {
                if (b["usesHook"] && b["enabled"]) {
                    if (this.RegisterOsHotkeys)
                        this._ApplyOsBinding(b, false)
                }
            }
            if (this.RegisterOsHotkeys)
                InstallKeybdHook(false)
        } else {
            if (this.RegisterOsHotkeys)
                InstallKeybdHook(true, !!reclaimPriority)
            if (reclaimPriority)
                this.ReclaimCount += 1
            if (this.RegisterOsHotkeys)
                this._RefreshOsBindings()
        }
        return this.HookEnabled
    }

    ; Reinstalls WH_KEYBOARD_LL on top of Windows' hook chain if another app pre-empted it.
    ReclaimHookPriority() {
        this.HookEnabled := true
        this.ReclaimCount += 1
        if (this.RegisterOsHotkeys)
            InstallKeybdHook(true, true)
        return this.ReclaimCount
    }

    SuspendAll(mode := -1) {
        Suspend(mode)
        return !!A_IsSuspended
    }

    BindMasterToggle(keySpec := "^!F12", callback := "") {
        fn := callback ? callback : (*) => this.SuspendAll(-1)
        return this.Bind(keySpec, fn, "global", Map("description", "Master Suspend Toggle", "suspendExempt", true))
    }

    ; Uses InputHook so chord keys never hold global hotkeys permanently open.
    BindLeader(triggerSpec, chordMap, timeoutMs := 1500, layer := "default") {
        cb := (*) => this._RunLeader(chordMap, timeoutMs)
        return this.Bind(triggerSpec, cb, layer, Map("description", "Leader Chord"))
    }

    GetConflicts() {
        return this.Conflicts
    }

    ListBindings(layer := "") {
        filter := StrLower(Trim(layer))
        out := []
        for _, b in this.Bindings {
            if (filter != "" && b["layer"] != filter)
                continue
            out.Push(Map(
                "raw", b["raw"],
                "normalized", b["normalized"],
                "layer", b["layer"],
                "enabled", b["enabled"],
                "usesHook", b["usesHook"],
                "passthrough", b["passthrough"],
                "wildcard", b["wildcard"],
                "description", b["description"]
            ))
        }
        return out
    }

    ExportStateJson() {
        out := '{"activeLayer":' . KeyManager._JsonStr(this.ActiveLayer)
        out .= ',"hookEnabled":' . (this.HookEnabled ? "true" : "false")
        out .= ',"reclaimCount":' . this.ReclaimCount
        out .= ',"bindingCount":' . this.Bindings.Length
        out .= ',"conflictCount":' . this.Conflicts.Length
        out .= ',"bindings":['
        for i, b in this.Bindings {
            if (i > 1)
                out .= ","
            out .= '{"raw":' . KeyManager._JsonStr(b["raw"])
            out .= ',"normalized":' . KeyManager._JsonStr(b["normalized"])
            out .= ',"layer":' . KeyManager._JsonStr(b["layer"])
            out .= ',"enabled":' . (b["enabled"] ? "true" : "false")
            out .= ',"usesHook":' . (b["usesHook"] ? "true" : "false")
            out .= ',"passthrough":' . (b["passthrough"] ? "true" : "false") . "}"
        }
        out .= '],"conflicts":['
        for i, c in this.Conflicts {
            if (i > 1)
                out .= ","
            out .= '{"type":' . KeyManager._JsonStr(c["type"])
            out .= ',"combo":' . KeyManager._JsonStr(c["combo"])
            out .= ',"layer":' . KeyManager._JsonStr(c["layer"])
            out .= ',"detail":' . KeyManager._JsonStr(c["detail"]) . "}"
        }
        out .= "]}"
        return out
    }

    static NormalizeKey(keySpec) {
        s := Trim(keySpec)
        isUp := false
        if (StrLen(s) > 3 && StrLower(SubStr(s, -2)) = " up") {
            isUp := true
            s := Trim(SubStr(s, 1, StrLen(s) - 3))
        }

        hasHookPrefix := false
        passthrough := false
        wildcard := false
        modSet := Map()

        while (StrLen(s) > 1) {
            c := SubStr(s, 1, 1)
            if (c = "$") {
                hasHookPrefix := true
                s := SubStr(s, 2)
            } else if (c = "~") {
                passthrough := true
                s := SubStr(s, 2)
            } else if (c = "*") {
                wildcard := true
                s := SubStr(s, 2)
            } else if (c = "^" || c = "!" || c = "+" || c = "#") {
                modSet[c] := true
                s := SubStr(s, 2)
            } else if ((c = "<" || c = ">") && StrLen(s) > 2) {
                pair := SubStr(s, 1, 2)
                p2 := SubStr(pair, 2, 1)
                if (p2 = "^" || p2 = "!" || p2 = "+" || p2 = "#") {
                    modSet[pair] := true
                    s := SubStr(s, 3)
                } else {
                    break
                }
            } else {
                break
            }
        }

        ; Support "Ctrl+Alt+K" and "Ctrl++" friendly strings too
        if (InStr(s, "+") && StrLen(s) > 1) {
            parts := []
            if (RegExMatch(s, "^(.+)\+\+$", &m)) {
                parts := StrSplit(m[1], "+")
                parts.Push("+")
            } else {
                parts := StrSplit(s, "+")
            }
            loop parts.Length - 1 {
                w := StrLower(Trim(parts[A_Index]))
                if (w = "ctrl" || w = "control")
                    modSet["^"] := true
                else if (w = "lctrl" || w = "lcontrol")
                    modSet["<^"] := true
                else if (w = "rctrl" || w = "rcontrol")
                    modSet[">^"] := true
                else if (w = "alt")
                    modSet["!"] := true
                else if (w = "lalt")
                    modSet["<!"] := true
                else if (w = "ralt")
                    modSet[">!"] := true
                else if (w = "shift")
                    modSet["+"] := true
                else if (w = "lshift")
                    modSet["<+"] := true
                else if (w = "rshift")
                    modSet[">+"] := true
                else if (w = "win")
                    modSet["#"] := true
                else if (w = "lwin")
                    modSet["<#"] := true
                else if (w = "rwin")
                    modSet[">#"] := true
            }
            s := Trim(parts[parts.Length])
        }

        baseKey := StrLower(Trim(s))
        if (baseKey = "return")
            baseKey := "enter"
        else if (baseKey = "esc")
            baseKey := "escape"

        canonMods := ""
        for _, sym in ["^", "<^", ">^", "!", "<!", ">!", "+", "<+", ">+", "#", "<#", ">#"] {
            if modSet.Has(sym)
                canonMods .= sym
        }

        normalized := canonMods . baseKey . (isUp ? " up" : "")
        effSpec := (hasHookPrefix ? "$" : "") . (passthrough ? "~" : "") . (wildcard ? "*" : "") . normalized
        return Map(
            "spec", effSpec,
            "normalized", normalized,
            "baseKey", baseKey,
            "modifiers", canonMods,
            "hasHookPrefix", hasHookPrefix,
            "passthrough", passthrough,
            "wildcard", wildcard,
            "isUp", isUp
        )
    }

    _SelectableLayers() {
        out := []
        for _, k in this.LayerOrder {
            if (k != "global")
                out.Push(k)
        }
        return out
    }

    static _HasAllModifierTokens(subMods, supMods) {
        if (subMods = "")
            return true
        i := 1
        len := StrLen(subMods)
        while (i <= len) {
            ch := SubStr(subMods, i, 1)
            tok := ch
            if ((ch = "<" || ch = ">") && i < len) {
                tok := SubStr(subMods, i, 2)
                i += 2
            } else {
                i += 1
            }
            if InStr(supMods, tok)
                continue
            ; Sided modifier <^ matches neutral ^ in a wildcard superset? Only if superset covers it.
            if (StrLen(tok) = 2 && InStr(supMods, SubStr(tok, 2, 1)))
                continue
            return false
        }
        return true
    }

    _FindConflicts(norm, lyrKey) {
        found := []
        for idx, existing in this.Bindings {
            if !existing["enabled"]
                continue
            sameLayer := (existing["layer"] = lyrKey)
            globalCross := (!sameLayer && (existing["layer"] = "global" || lyrKey = "global"))
            if (sameLayer && existing["normalized"] = norm["normalized"] && !norm["passthrough"] && !existing["passthrough"]) {
                found.Push(Map(
                    "type", "duplicate",
                    "combo", norm["normalized"],
                    "layer", lyrKey,
                    "existingIndex", idx,
                    "detail", "Duplicate hotkey '" . norm["normalized"] . "' already bound in layer '" . lyrKey . "'"
                ))
            } else if ((sameLayer || globalCross) && existing["baseKey"] = norm["baseKey"] && (existing["wildcard"] != norm["wildcard"]) && !existing["isUp"] && !norm["isUp"]) {
                wcMods := existing["wildcard"] ? existing["modifiers"] : norm["modifiers"]
                spMods := existing["wildcard"] ? norm["modifiers"] : existing["modifiers"]
                if KeyManager._HasAllModifierTokens(wcMods, spMods) {
                    found.Push(Map(
                        "type", "wildcard_shadow",
                        "combo", norm["normalized"],
                        "layer", lyrKey,
                        "existingIndex", idx,
                        "detail", "Wildcard '*' hotkey shadows modified hotkey on '" . norm["baseKey"] . "' in layer '" . lyrKey . "'"
                    ))
                }
            } else if (globalCross && existing["normalized"] = norm["normalized"] && !norm["passthrough"] && !existing["passthrough"]) {
                found.Push(Map(
                    "type", "global_overlap",
                    "combo", norm["normalized"],
                    "layer", lyrKey,
                    "existingIndex", idx,
                    "detail", "Layer '" . lyrKey . "' binding '" . norm["normalized"] . "' overlaps global binding"
                ))
            }
        }
        return found
    }

    _SetEnabled(keySpec, layer, state) {
        lyrKey := StrLower(Trim(layer))
        norm := KeyManager.NormalizeKey(keySpec)
        count := 0
        for _, b in this.Bindings {
            if (b["layer"] = lyrKey && b["normalized"] = norm["normalized"]) {
                b["enabled"] := !!state
                if (this.RegisterOsHotkeys)
                    this._ApplyOsBinding(b, b["enabled"])
                count += 1
            }
        }
        return count
    }

    _DisableBindingAt(idx) {
        if (idx >= 1 && idx <= this.Bindings.Length) {
            b := this.Bindings[idx]
            b["enabled"] := false
            if (this.RegisterOsHotkeys)
                this._ApplyOsBinding(b, false)
        }
    }

    _LayerCondFn(lyrKey) {
        if this.Layers.Has(lyrKey) {
            meta := this.Layers[lyrKey]
            if (meta is Map && meta.Has("condFn"))
                return meta["condFn"]
        }
        if (lyrKey = "global")
            return ""
        return (*) => (this.ActiveLayer = lyrKey)
    }

    _ApplyOsBinding(entry, turnOn) {
        cond := this._LayerCondFn(entry["layer"])
        if (cond)
            HotIf(cond)
        else
            HotIf()
        try {
            if (turnOn && (this.HookEnabled || !entry["usesHook"])) {
                opt := entry["suspendExempt"] ? "On S" : "On"
                try {
                    Hotkey(entry["effective"], entry["callback"], opt)
                    entry["registered"] := true
                } catch as err {
                    if (entry["suspendExempt"]) {
                        Hotkey(entry["effective"], entry["callback"], "On")
                        entry["registered"] := true
                    } else {
                        this.Conflicts.Push(Map(
                            "type", "hotkey_error",
                            "combo", entry["normalized"],
                            "layer", entry["layer"],
                            "detail", err.Message
                        ))
                    }
                }
            } else if (entry.Has("registered") && entry["registered"]) {
                try {
                    Hotkey(entry["effective"], "Off")
                    entry["registered"] := false
                } catch as err {
                    if !InStr(err.Message, "Nonexistent")
                        this.Conflicts.Push(Map(
                            "type", "hotkey_error",
                            "combo", entry["normalized"],
                            "layer", entry["layer"],
                            "detail", err.Message
                        ))
                    else
                        entry["registered"] := false
                }
            }
        } finally {
            HotIf()
        }
    }

    _RefreshOsBindings() {
        for _, b in this.Bindings
            this._ApplyOsBinding(b, b["enabled"])
    }

    _RunLeader(chordMap, timeoutMs) {
        if (this._LeaderActive)
            return
        this._LeaderActive := true
        ih := InputHook("L1 T" . (timeoutMs / 1000.0), "{Escape}")
        try {
            ih.Start()
            ih.Wait()
            if (ih.EndReason = "EndKey" && ih.EndKey = "Escape")
                return
            k := ih.Input
        } finally {
            ih.Stop()
            this._LeaderActive := false
        }
        if (k = "")
            return
        if (chordMap.Has(k))
            chordMap[k].Call()
        else if (chordMap.Has(StrLower(k)))
            chordMap[StrLower(k)].Call()
    }

    static _JsonStr(val) {
        s := String(val)
        s := StrReplace(s, "\", "\\")
        s := StrReplace(s, '"', '\"')
        s := StrReplace(s, "`n", "\n")
        s := StrReplace(s, "`r", "\r")
        s := StrReplace(s, "`t", "\t")
        return '"' . s . '"'
    }
}
