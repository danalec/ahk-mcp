// Shared 14-theme Studio & Tactical HUD system (ported from ahk-mcp-monitor/crates/core/src/theme.rs).
// Default theme: Evangelion UI ("eva"). Split into <8 KB chunks for MSVC C2026 safety.

#pragma once

#include "../common/encoding.h"
#include "../common/json.h"

#include <windows.h>
#include <cstdint>
#include <cstring>
#include <string>

namespace hub {
namespace ui_themes {

inline std::string SanitizeThemeSlug(const std::string &raw)
{
    std::string low = enc::ToLowerAscii(enc::TrimAscii(raw));
    std::string out;
    out.reserve(low.size());
    for (char c : low)
    {
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_')
            out.push_back(c);
    }
    return out;
}

inline std::string NormalizeKnownTheme(const std::string &raw)
{
    static const char *const kKnown[] = {
        "eva", "obsidian", "amber", "nord", "oled", "crt", "synthwave",
        "silver", "dracula", "gruvbox", "mocha", "solarized", "tr808", "barbie"
    };
    std::string slug = SanitizeThemeSlug(raw);
    for (const char *k : kKnown)
    {
        if (slug == k)
            return slug;
    }
    return std::string();
}

inline std::wstring GetMonitorStatePathW()
{
    std::wstring base = enc::EnvW(L"LOCALAPPDATA");
    if (base.empty())
        base = enc::EnvW(L"APPDATA");
    if (base.empty())
        return std::wstring();
    while (!base.empty() && (base.back() == L'\\' || base.back() == L'/'))
        base.pop_back();
    return base + L"\\ahk-mcp-monitor\\state.json";
}

inline uint64_t GetFileWriteTime64(const std::wstring &path)
{
    if (path.empty())
        return 0;
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad))
        return 0;
    return ((uint64_t)fad.ftLastWriteTime.dwHighDateTime << 32) |
           (uint64_t)fad.ftLastWriteTime.dwLowDateTime;
}

inline std::string ReadMonitorStateTextW(const std::wstring &path)
{
    if (path.empty())
        return std::string();
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return std::string();
    LARGE_INTEGER sz{};
    std::string txt;
    if (GetFileSizeEx(h, &sz) && sz.QuadPart > 0 && sz.QuadPart < 262144)
    {
        txt.resize((size_t)sz.QuadPart);
        DWORD rd = 0;
        if (ReadFile(h, &txt[0], (DWORD)txt.size(), &rd, nullptr))
            txt.resize((size_t)rd);
        else
            txt.clear();
    }
    CloseHandle(h);
    return txt;
}

inline std::string ReadMonitorThemeSlug()
{
    std::string txt = ReadMonitorStateTextW(GetMonitorStatePathW());
    if (txt.empty())
        return std::string();
    json::Value doc;
    if (!json::Parse(txt, doc) || !doc.IsObject())
        return std::string();
    const json::Value *tv = doc.find("theme");
    if (!tv || !tv->IsString())
        return std::string();
    return NormalizeKnownTheme(tv->AsString());
}

inline bool WriteMonitorThemeSlug(const std::string &theme_slug)
{
    std::string clean = NormalizeKnownTheme(theme_slug);
    std::wstring path = GetMonitorStatePathW();
    if (clean.empty() || path.empty())
        return false;

    size_t slash = path.find_last_of(L"\\/");
    if (slash != std::wstring::npos)
        CreateDirectoryW(path.substr(0, slash).c_str(), nullptr);

    json::Value doc;
    std::string existing = ReadMonitorStateTextW(path);
    if (existing.empty() || !json::Parse(existing, doc) || !doc.IsObject())
        doc = json::Value::Object();
    doc.Set("theme", json::Value::String(clean));

    std::string out = json::Dump(doc);
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    DWORD written = 0;
    BOOL ok = WriteFile(h, out.data(), (DWORD)out.size(), &written, nullptr);
    CloseHandle(h);
    return ok != FALSE && written == out.size();
}

inline std::string HtmlOpeningTag(const std::string &monitor_theme)
{
    std::string eff = NormalizeKnownTheme(monitor_theme);
    if (eff.empty())
        eff = "eva";
    return std::string("<!DOCTYPE html>\n<html lang=\"en\" data-theme=\"") + eff +
           "\" data-hud=\"" + (eff == "eva" ? "1" : "0") + "\">\n";
}

inline const char kThemesCss[] = R"AHKTHEME(
:root{
  --bg:#030203;--dot:#26150a;--p1:#0b0607;--p2:#12090a;--oled:#050304;
  --ln:#b4641b;--ln2:#9e5818;--hdr-ln:#f08724;
  --fg:#f4e8dc;--fg2:#f6c08a;--mut:#b06a33;
  --acc:#f08724;--acc-fg:#0b0607;--alert:#ff2218;
  --ok:#5ee39b;--warn:#f08724;--err:#ff2218;--inf:#4c96ff;--vio:#55f0b1;
  --btn:#12090a;--btn-hov:#26120b;--btn-act:#4a0700;--btn-act-bd:#ff2218;
  --danger-bg:#3a0b09;--danger-bd:#ff2218;--danger-fg:#ffd2cc;
  --ok-bg:#102e1e;--ok-bd:#5ee39b;--ok-fg:#c4ffe0;
  --bar-bg:#1a0808;--row-hov:#160b0d;--cur-bg:rgba(240,135,36,.18);
  --rad:0px;--rad-sm:0px;
}
html[data-hud="1"] body{
  background-image:radial-gradient(var(--dot) 1px,transparent 1px);
  background-size:14px 14px;
}
.eva-hazard{
  display:none;height:6px;
  background:repeating-linear-gradient(-45deg,#eaa626 0 5px,#47190d 5px 10px);
  border-bottom:1px solid var(--ln);
}
html[data-hud="1"] .eva-hazard{display:block}
html[data-hud="1"] header{border-bottom:1px solid var(--hdr-ln)}
html[data-hud="1"] .brand{
  text-transform:uppercase;letter-spacing:1.4px;
  text-shadow:0 0 8px rgba(240,135,36,.42);
}
html[data-hud="1"] .card{box-shadow:inset 0 1px 0 rgba(240,135,36,.22)}
html[data-hud="1"] .card h3{
  text-transform:uppercase;letter-spacing:.8px;
  color:var(--fg2);border-bottom:1px solid var(--ln2);
}
html[data-hud="1"] .badge{
  border:1px solid color-mix(in srgb,currentColor 42%,transparent);
}
.b-ok{background:color-mix(in srgb,var(--ok) 18%,transparent);color:var(--ok)}
.b-warn{background:color-mix(in srgb,var(--warn) 20%,transparent);color:var(--warn)}
.b-err{background:color-mix(in srgb,var(--err) 22%,transparent);color:var(--err)}
.b-inf{background:color-mix(in srgb,var(--inf) 18%,transparent);color:var(--inf)}
.b-vio{background:color-mix(in srgb,var(--vio) 18%,transparent);color:var(--vio)}
)AHKTHEME";

inline const char kThemesJs[] = R"AHKTHEME(
(function(){
var DEFAULTS = {
  dangerBg:"#3a161b",dangerBd:"#7f1d1d",dangerFg:"#fecaca",
  okBg:"#123428",okBd:"#065f46",okFg:"#a7f3d0",rad:"6px",radSm:"4px"
};
window.__AHK_THEMES__ = [
  {id:"eva",label:"Evangelion UI",hud:1,
    bg:"#030203",dot:"#26150a",p1:"#0b0607",p2:"#12090a",oled:"#050304",
    ln:"#b4641b",ln2:"#9e5818",hdrLn:"#f08724",fg:"#f4e8dc",fg2:"#f6c08a",mut:"#b06a33",
    acc:"#f08724",accFg:"#0b0607",alert:"#ff2218",ok:"#5ee39b",warn:"#f08724",err:"#ff2218",inf:"#4c96ff",vio:"#55f0b1",
    btn:"#12090a",btnHov:"#26120b",btnAct:"#4a0700",btnActBd:"#ff2218",
    dangerBg:"#3a0b09",dangerBd:"#ff2218",dangerFg:"#ffd2cc",okBg:"#102e1e",okBd:"#5ee39b",okFg:"#c4ffe0",
    barBg:"#1a0808",rowHov:"#160b0d",curBg:"rgba(240,135,36,.18)",rad:"0px",radSm:"0px"},
  {id:"obsidian",label:"Obsidian Rack",hud:0,
    bg:"#0d0f13",dot:"#222630",p1:"#1b1f27",p2:"#252a36",oled:"#090c11",
    ln:"#353b48",ln2:"#262a33",hdrLn:"#383d48",fg:"#f0f3f8",fg2:"#b4bccb",mut:"#7a8294",
    acc:"#4c8bf5",accFg:"#ffffff",alert:"#ff4757",ok:"#2ee572",warn:"#ffb020",err:"#ff4757",inf:"#38c8ff",vio:"#b678ff",
    btn:"#232833",btnHov:"#2e3544",btnAct:"#1f3a5c",btnActBd:"#529aff",
    barBg:"#1c2028",rowHov:"#222732",curBg:"rgba(76,139,245,.18)"},
  {id:"amber",label:"Vintage Amber",hud:0,
    bg:"#120e0b",dot:"#2c241c",p1:"#221c16",p2:"#30271f",oled:"#110c07",
    ln:"#4a3c2f",ln2:"#382e24",hdrLn:"#4e4034",fg:"#f8ecdc",fg2:"#ceb89e",mut:"#8c7964",
    acc:"#ffa733",accFg:"#120e0b",alert:"#ff524a",ok:"#4ce07a",warn:"#ffae24",err:"#ff524a",inf:"#ffbd59",vio:"#e088ff",
    btn:"#2e261f",btnHov:"#3c3127",btnAct:"#543918",btnActBd:"#ffb03a",
    barBg:"#251e18",rowHov:"#2b241d",curBg:"rgba(255,167,51,.18)"},
  {id:"nord",label:"Nord Studio",hud:0,
    bg:"#1b1f27",dot:"#2f3644",p1:"#272d38",p2:"#343c4c",oled:"#171b22",
    ln:"#465063",ln2:"#3b4252",hdrLn:"#4c566a",fg:"#eceff4",fg2:"#c4ccdb",mut:"#8892a6",
    acc:"#88c0d0",accFg:"#171b22",alert:"#bf616a",ok:"#8fd18a",warn:"#ebcb8b",err:"#bf616a",inf:"#88c0d0",vio:"#b48ead",
    btn:"#323947",btnHov:"#3e4759",btnAct:"#2c4b60",btnActBd:"#88c0d0",
    barBg:"#252b36",rowHov:"#303746",curBg:"rgba(136,192,208,.18)"},
  {id:"oled",label:"High-Contrast OLED",hud:0,
    bg:"#020304",dot:"#181c24",p1:"#0b0d12",p2:"#131720",oled:"#000000",
    ln:"#384254",ln2:"#2e3440",hdrLn:"#485060",fg:"#ffffff",fg2:"#d0d8e6",mut:"#8490a4",
    acc:"#00d8ff",accFg:"#000000",alert:"#ff2e4c",ok:"#00ff78",warn:"#ffc400",err:"#ff2e4c",inf:"#00e5ff",vio:"#d47aff",
    btn:"#141822",btnHov:"#202838",btnAct:"#0c3c5a",btnActBd:"#00d8ff",
    barBg:"#12161e",rowHov:"#141820",curBg:"rgba(0,216,255,.18)"},
  {id:"crt",label:"Phosphor CRT",hud:0,
    bg:"#040906",dot:"#10281a",p1:"#0a140e",p2:"#122419",oled:"#030805",
    ln:"#20482e",ln2:"#183423",hdrLn:"#1f422c",fg:"#b8ffce",fg2:"#74d696",mut:"#3c8458",
    acc:"#39ff84",accFg:"#030805",alert:"#ff4e50",ok:"#36ff7a",warn:"#d8f038",err:"#ff4e50",inf:"#38ff9c",vio:"#7ae8ff",
    btn:"#0f2015",btnHov:"#183222",btnAct:"#144828",btnActBd:"#39ff84",
    barBg:"#0e2015",rowHov:"#102016",curBg:"rgba(57,255,132,.18)"},
  {id:"synthwave",label:"Synthwave '84",hud:0,
    bg:"#110a20",dot:"#2b1848",p1:"#1e1336",p2:"#2b1b4e",oled:"#0c0718",
    ln:"#522e82",ln2:"#3e2264",hdrLn:"#5a328a",fg:"#f8e8ff",fg2:"#d2b4f2",mut:"#8c6cb8",
    acc:"#00eaff",accFg:"#0c0718",alert:"#ff3b8e",ok:"#36f9b8",warn:"#fedc42",err:"#ff3b8e",inf:"#00eaff",vio:"#ff58cc",
    btn:"#2a1b4a",btnHov:"#3a2564",btnAct:"#1a4264",btnActBd:"#00eaff",
    barBg:"#21143a",rowHov:"#281a47",curBg:"rgba(0,234,255,.18)"},
  {id:"silver",label:"Eurorack Silver",hud:0,
    bg:"#c8cfda",dot:"#abb4c2",p1:"#e9edf2",p2:"#d6dce6",oled:"#f2f5f9",
    ln:"#8d97a8",ln2:"#8a94a4",hdrLn:"#7a8494",fg:"#151b24",fg2:"#343e50",mut:"#5c6678",
    acc:"#0a5cc4",accFg:"#ffffff",alert:"#c61d32",ok:"#0e8f46",warn:"#c45b00",err:"#c61d32",inf:"#0275be",vio:"#7a28b8",
    btn:"#d3d9e3",btnHov:"#e1e6ee",btnAct:"#b6d4f2",btnActBd:"#0a5cc4",
    dangerBg:"#f8d7dc",dangerBd:"#c61d32",dangerFg:"#7f101d",okBg:"#d3f3e0",okBd:"#0e8f46",okFg:"#0b4f27",
    barBg:"#bcc4d0",rowHov:"#f3f6fa",curBg:"rgba(10,92,196,.15)"},
  {id:"dracula",label:"Dracula Rack",hud:0,
    bg:"#191a22",dot:"#2d3042",p1:"#282a36",p2:"#343748",oled:"#14161e",
    ln:"#545978",ln2:"#3b3e52",hdrLn:"#4e5470",fg:"#f8f8f2",fg2:"#c8cce0",mut:"#7a84aa",
    acc:"#bd93f9",accFg:"#14161e",alert:"#ff5555",ok:"#50fa7b",warn:"#f1fa8c",err:"#ff5555",inf:"#8be9fd",vio:"#ff79c6",
    btn:"#323546",btnHov:"#40445a",btnAct:"#3e2e64",btnActBd:"#bd93f9",
    barBg:"#232532",rowHov:"#313444",curBg:"rgba(189,147,249,.18)"},
  {id:"gruvbox",label:"Gruvbox Studio",hud:0,
    bg:"#191716",dot:"#342e29",p1:"#282523",p2:"#38332e",oled:"#151312",
    ln:"#584f45",ln2:"#423b34",hdrLn:"#5a5148",fg:"#fbf1c7",fg2:"#d5c4a1",mut:"#928374",
    acc:"#fe8019",accFg:"#151312",alert:"#fb4934",ok:"#b8bb26",warn:"#fabd2f",err:"#fb4934",inf:"#83a598",vio:"#d3869b",
    btn:"#342f2b",btnHov:"#423c36",btnAct:"#563316",btnActBd:"#fe8019",
    barBg:"#26221f",rowHov:"#322e2b",curBg:"rgba(254,128,25,.18)"},
  {id:"mocha",label:"Catppuccin Mocha",hud:0,
    bg:"#11111b",dot:"#252638",p1:"#1e1e2e",p2:"#2b2b42",oled:"#0e0e16",
    ln:"#45475a",ln2:"#313244",hdrLn:"#45475a",fg:"#cdd6f4",fg2:"#a6adc8",mut:"#6c7086",
    acc:"#89b4fa",accFg:"#0e0e16",alert:"#f38ba8",ok:"#a6e3a1",warn:"#f9e2af",err:"#f38ba8",inf:"#74c7ec",vio:"#cba6f7",
    btn:"#292a3e",btnHov:"#353750",btnAct:"#243c62",btnActBd:"#89b4fa",
    barBg:"#1f2030",rowHov:"#27273b",curBg:"rgba(137,180,250,.18)"},
  {id:"solarized",label:"Solarized Lab",hud:0,
    bg:"#001e26",dot:"#0b3b47",p1:"#042d38",p2:"#0b404e",oled:"#001820",
    ln:"#1e5766",ln2:"#144854",hdrLn:"#235b6a",fg:"#fdf6e3",fg2:"#b2bfbf",mut:"#657b83",
    acc:"#268bd2",accFg:"#fdf6e3",alert:"#dc322f",ok:"#859900",warn:"#b58900",err:"#dc322f",inf:"#2aa198",vio:"#6c71c4",
    btn:"#083845",btnHov:"#0e4655",btnAct:"#0e4b6e",btnActBd:"#268bd2",
    barBg:"#042933",rowHov:"#093946",curBg:"rgba(38,139,210,.2)"},
  {id:"tr808",label:"TR-808 Drum Rack",hud:0,
    bg:"#131315",dot:"#292828",p1:"#222225",p2:"#302f32",oled:"#100f10",
    ln:"#4d4a47",ln2:"#383634",hdrLn:"#4e4c4a",fg:"#f7f2e8",fg2:"#ccc4b8",mut:"#847e76",
    acc:"#ff5a1f",accFg:"#100f10",alert:"#ec3228",ok:"#36d86a",warn:"#facb26",err:"#ec3228",inf:"#ff6b2b",vio:"#f4d03f",
    btn:"#2e2d30",btnHov:"#3c3a3e",btnAct:"#642612",btnActBd:"#ff6b2b",
    barBg:"#201f22",rowHov:"#2b2b2e",curBg:"rgba(255,90,31,.18)"},
  {id:"barbie",label:"Barbie Shock",hud:0,
    bg:"#b8106a",dot:"#de2a8a",p1:"#6e0b42",p2:"#9e1262",oled:"#380522",
    ln:"#ff69b4",ln2:"#ff7ac2",hdrLn:"#ff7ac2",fg:"#fff5fb",fg2:"#ffc6e6",mut:"#ffb0dc",
    acc:"#ffe6f4",accFg:"#6e0b42",alert:"#ff2e4c",ok:"#36ff9b",warn:"#ffe042",err:"#ff2e4c",inf:"#5cf6ff",vio:"#ff9ef4",
    btn:"#8c0e56",btnHov:"#b0146c",btnAct:"#ff1493",btnActBd:"#ffffff",
    barBg:"#4b082e",rowHov:"#860f52",curBg:"rgba(255,230,244,.2)"}
];
var MAP = {};
window.__AHK_THEMES__.forEach(function(t){ MAP[t.id] = t; });
var VARS = [
  ["--bg","bg"],["--dot","dot"],["--p1","p1"],["--p2","p2"],["--oled","oled"],
  ["--ln","ln"],["--ln2","ln2"],["--hdr-ln","hdrLn"],
  ["--fg","fg"],["--fg2","fg2"],["--mut","mut"],
  ["--acc","acc"],["--acc-fg","accFg"],["--alert","alert"],
  ["--ok","ok"],["--warn","warn"],["--err","err"],["--inf","inf"],["--vio","vio"],
  ["--btn","btn"],["--btn-hov","btnHov"],["--btn-act","btnAct"],["--btn-act-bd","btnActBd"],
  ["--danger-bg","dangerBg"],["--danger-bd","dangerBd"],["--danger-fg","dangerFg"],
  ["--ok-bg","okBg"],["--ok-bd","okBd"],["--ok-fg","okFg"],
  ["--bar-bg","barBg"],["--row-hov","rowHov"],["--cur-bg","curBg"],
  ["--rad","rad"],["--rad-sm","radSm"]
];
window.__ahkApplyTheme = function(id, saveLocal){
  var t = MAP[id] || MAP.eva;
  var root = document.documentElement;
  root.dataset.theme = t.id;
  root.dataset.hud = t.hud ? "1" : "0";
  VARS.forEach(function(pair){
    root.style.setProperty(pair[0], t[pair[1]] != null ? t[pair[1]] : DEFAULTS[pair[1]]);
  });
  if (saveLocal !== false){
    try{ localStorage.setItem("ahk-mcp-theme", t.id); }catch(_){}
  }
  return t;
};
window.__ahkInitTheme = function(sel, onChange){
  var qp = "";
  try{ qp = (new URLSearchParams(location.search).get("theme") || "").toLowerCase(); }catch(_){}
  var mon = String(window.__AHK_MONITOR_THEME__ || "").toLowerCase();
  var saved = "";
  try{ saved = localStorage.getItem("ahk-mcp-theme") || ""; }catch(_){}
  var initId = MAP[qp] ? qp : (MAP[mon] ? mon : (MAP[saved] ? saved : "eva"));
  if (sel){
    sel.innerHTML = "";
    window.__AHK_THEMES__.forEach(function(t){
      var o = document.createElement("option");
      o.value = t.id; o.textContent = t.label;
      sel.appendChild(o);
    });
    sel.value = initId;
    sel.onchange = function(){
      var t = window.__ahkApplyTheme(sel.value, true);
      if (onChange) onChange(t, true);
    };
  }
  var cur = window.__ahkApplyTheme(initId, true);
  if (onChange) onChange(cur, false);
  return cur;
};
})();
)AHKTHEME";

} // namespace ui_themes
} // namespace hub
