// Self-contained offline Live Inspector, Co-Debug & Time-Travel SPA for ahk-mcp --ui.
// Split into <11 KB chunks to stay well under MSVC C2026 literal limits.

#pragma once

#include "ui_themes.h"
#include <string>

namespace hub {
namespace web_ui_detail {

inline const char kPart1[] = R"AHKUI(<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>AHK-MCP Live Inspector &amp; Co-Debugger</title>
<style>
)AHKUI";

inline const char kPart1b[] = R"AHKUI(
*{box-sizing:border-box}
body{margin:0;background:var(--bg);color:var(--fg);font:12.5px/1.45 ui-monospace,SFMono-Regular,Consolas,monospace}
header{display:flex;flex-wrap:wrap;gap:8px;align-items:center;justify-content:space-between;padding:8px 12px;background:var(--p1);border-bottom:1px solid var(--ln)}
.brand{font-weight:700;color:var(--acc);letter-spacing:.5px}
.row{display:flex;flex-wrap:wrap;gap:6px;align-items:center}
button,select,input,textarea{background:var(--oled);color:var(--fg);border:1px solid var(--ln);border-radius:var(--rad-sm);padding:4px 8px;font:inherit}
button{background:var(--btn);cursor:pointer}
button:hover{background:var(--btn-hov);border-color:var(--acc)}
button.danger{background:var(--danger-bg);border-color:var(--danger-bd);color:var(--danger-fg)}
button.danger:hover{border-color:var(--err)}
button.okbtn{background:var(--ok-bg);border-color:var(--ok-bd);color:var(--ok-fg)}
button.acc{background:var(--acc);color:var(--acc-fg);border-color:var(--acc);font-weight:700}
.led{display:inline-block;width:9px;height:9px;border-radius:50%;background:var(--ok);margin-right:4px;vertical-align:middle}
.led.off{background:var(--err)}
.toolbar{padding:7px 12px;background:var(--p2);border-bottom:1px solid var(--ln);display:flex;flex-wrap:wrap;gap:6px;align-items:center;justify-content:space-between}
.grid{display:grid;grid-template-columns:1.1fr 1fr;gap:10px;padding:10px 12px}
@media(max-width:1060px){.grid{grid-template-columns:1fr}}
.card{background:var(--p1);border:1px solid var(--ln);border-radius:var(--rad);display:flex;flex-direction:column;min-height:220px;overflow:hidden}
.card h3{margin:0;padding:6px 10px;background:var(--p2);border-bottom:1px solid var(--ln);font-size:12px;color:var(--mut);display:flex;justify-content:space-between;align-items:center;gap:6px}
.scroll{overflow:auto;max-height:290px;padding:4px 0}
.item{padding:4px 10px;border-bottom:1px solid var(--ln2);font-size:12px}
.item:hover{background:var(--row-hov)}
.badge{display:inline-block;padding:1px 5px;border-radius:var(--rad-sm);font-size:10.5px;font-weight:700;margin-right:5px}
.code-line{display:grid;grid-template-columns:44px 1fr;gap:6px;padding:1px 8px;white-space:pre}
.code-line.cur{background:var(--cur-bg);border-left:3px solid var(--alert)}
.ln{color:var(--mut);text-align:right;user-select:none}
.bar-wrap{height:4px;background:var(--bar-bg);border-radius:var(--rad-sm);margin-top:3px;overflow:hidden}
.bar-fill{height:100%;background:var(--acc)}
.modal{position:fixed;inset:0;background:rgba(0,0,0,.65);display:none;align-items:center;justify-content:center;z-index:20}
.modal.open{display:flex}
.modal-box{background:var(--p1);border:1px solid var(--ln);border-radius:var(--rad);padding:14px;width:min(680px,94vw);display:flex;flex-direction:column;gap:8px}
.mut{color:var(--mut)}
</style>
</head>
<body>
)AHKUI";

inline const char kPart2[] = R"AHKUI(
<div class="eva-hazard"></div>
<header>
  <div class="row">
    <span class="brand">AHK-MCP LIVE INSPECTOR</span>
    <span id="sseStatus" class="mut"><span class="led"></span>SSE Connecting...</span>
    <span id="hubMeta" class="mut"></span>
  </div>
  <div class="row">
    <label class="mut">Theme:</label>
    <select id="themeSel" title="Switch UI theme (ahk-mcp-monitor palettes)"></select>
    <label class="mut">Session:</label>
    <select id="sessSel" style="min-width:220px"></select>
    <button id="btnLaunchDlg" class="acc">+ Launch</button>
    <button id="btnAttachDlg">Attach PID</button>
    <button id="btnRefresh">Refresh</button>
  </div>
</header>
<div class="toolbar">
  <div class="row">
    <button id="btnContinue" class="okbtn">Continue</button>
    <button id="btnPause">Pause</button>
    <button id="btnStepOver">Step Over</button>
    <button id="btnStepIn">Step Into</button>
    <button id="btnStepOut">Step Out</button>
    <button id="btnDetach">Detach</button>
    <button id="btnTerm" class="danger">Terminate</button>
  </div>
  <div class="row">
    <span id="sessBadge" class="badge b-inf">no session</span>
    <a id="lnkExportHtml" href="#" target="_blank"><button>Export .html</button></a>
    <a id="lnkExportSp" href="#" target="_blank"><button>Export Speedscope</button></a>
  </div>
</div>
<div class="grid">
  <!-- 1. Hotkey & Key Timeline -->
  <div class="card">
    <h3>
      <span>Hotkey &amp; Key Timeline</span>
      <span class="row">
        <button id="btnDisHooks" class="danger">Disable Hooks</button>
        <button id="btnEnHooks" class="okbtn">Enable Hooks</button>
        <button id="btnReclaimHooks">Reclaim Hooks</button>
        <button id="btnReplayKey">Replay Key</button>
      </span>
    </h3>
    <div id="conflictsBox" style="padding:4px 10px;border-bottom:1px solid var(--ln)"></div>
    <div id="keyBox" class="scroll"></div>
  </div>
  <!-- 2. Headless Dialog & GUI Feed -->
  <div class="card">
    <h3>
      <span>Headless Dialogs &amp; Memory GUIs</span>
      <span class="row">
        <button id="btnGuiShow" class="acc">Render Window Now</button>
        <button id="btnGuiHide">Hide GUI</button>
      </span>
    </h3>
    <div id="dlgBox" class="scroll"></div>
  </div>
  <!-- 3. Live Watch, Stack & Profiler Heatmap -->
  <div class="card">
    <h3>
      <span>Live Watch, Stack &amp; Profiler Heatmap</span>
      <span class="row">
        <input id="watchInput" placeholder="Add watch expr (e.g. hits.Length)" style="width:200px">
        <button id="btnAddWatch">+ Watch</button>
      </span>
    </h3>
    <div id="watchBox" style="padding:4px 10px;border-bottom:1px solid var(--ln)"></div>
    <div id="stackProfBox" class="scroll"></div>
  </div>
  <!-- 4. Time-Travel Scrubber -->
  <div class="card">
    <h3>
      <span>Time-Travel Scrubber</span>
      <span class="row">
        <button id="btnSnap">Snapshot</button>
        <button id="btnLast200">-200ms</button>
        <input id="tlScrub" type="range" min="0" max="0" value="0" style="width:140px;accent-color:var(--acc)">
        <span id="tlPos" class="mut">0/0</span>
      </span>
    </h3>
    <div id="tlInfo" style="padding:4px 10px;border-bottom:1px solid var(--ln)" class="mut"></div>
    <div id="tlSrc" class="scroll"></div>
  </div>
  <!-- 5. Live REPL & #HotIf / WinTitle Scratchpad -->
  <div class="card" style="grid-column:1 / -1;min-height:190px">
    <h3>
      <span>Live REPL &amp; #HotIf / WinTitle Scratchpad</span>
      <span class="row">
        <button class="qtest" data-expr='WinExist("A")'>WinExist("A")</button>
        <button class="qtest" data-expr='WinGetTitle("A")'>WinGetTitle("A")</button>
        <button class="qtest" data-expr="A_TickCount">A_TickCount</button>
        <input id="keyCombo" value="^+k" style="width:90px" title="Combo to load">
        <select id="injSrc"><option value="auto">auto</option><option value="hotkey">hotkey</option><option value="ll_hook">ll_hook</option></select>
        <button id="btnDispatchKey">Load Key</button>
      </span>
    </h3>
    <div style="display:flex;gap:6px;padding:6px 10px;border-bottom:1px solid var(--ln)">
      <input id="replIn" placeholder="Evaluate AHK expression, function call, or #HotIf condition (runs live without pausing)..." style="flex:1">
      <button id="btnEval" class="acc">Eval</button>
    </div>
    <div id="replOut" class="scroll" style="max-height:170px;padding:6px 10px;white-space:pre-wrap"></div>
  </div>
</div>
)AHKUI";

inline const char kPart3[] = R"AHKUI(
<!-- Modals -->
<div class="modal" id="launchModal">
  <div class="modal-box">
    <strong>Launch AHK Session</strong>
    <div class="row">
      <label>Interpreter:</label>
      <select id="lnInterp"><option>v2.1</option><option>v2</option><option>v1</option><option>h-v2</option><option>h-v1</option><option>auto</option></select>
      <label><input type="checkbox" id="lnStop" checked> stop_on_entry</label>
      <label><input type="checkbox" id="lnHeadless" checked> headless</label>
      <label><input type="checkbox" id="lnBlockHooks" checked> block_hooks</label>
      <label><input type="checkbox" id="lnTrace" checked> trace</label>
    </div>
    <input id="lnFile" placeholder="Optional .ahk file path (leave empty to run source below)">
    <textarea id="lnSrc" rows="8">#NoTrayIcon
Persistent()
InstallKeybdHook()
counter := 1
MsgBox("Hello headless inspector", "Inspector")
Loop {
    Sleep(50)
}</textarea>
    <div class="row" style="justify-content:flex-end">
      <button id="btnLaunchCancel">Cancel</button>
      <button id="btnLaunchGo" class="acc">Launch</button>
    </div>
  </div>
</div>
<div class="modal" id="attachModal">
  <div class="modal-box">
    <strong>Attach to Running AutoHotkey Process</strong>
    <div id="procList" class="scroll" style="max-height:240px"></div>
    <div class="row" style="justify-content:flex-end">
      <button id="btnAttachCancel">Close</button>
    </div>
  </div>
</div>
<script>
(function(){
const TOKEN = window.__AHK_TOKEN__ || "";
let curSid = "";
let curSnap = null;
let tlEvents = [];
let lastKeyCombo = "^+k";
const watches = ["counter", "A_LineNumber", "A_TickCount"];
const replHist = [];
let histIdx = -1;

function esc(s){
  return String(s == null ? "" : s).replace(/&/g,"&amp;").replace(/</g,"&lt;").replace(/>/g,"&gt;");
}

async function apiGet(url){
  const r = await fetch(url, {cache:"no-store"});
  return r.json();
}

async function callTool(tool, args){
  const r = await fetch("/api/tool", {
    method:"POST",
    headers:{"Content-Type":"application/json","X-AHK-Token":TOKEN},
    body:JSON.stringify({tool, arguments: args || {}})
  });
  return r.json();
}

async function refreshSessions(preferSid){
  try{
    const d = await apiGet("/api/sessions");
    const sel = document.getElementById("sessSel");
    const list = d.sessions || [];
    const old = preferSid || curSid;
    sel.innerHTML = "";
    list.forEach(s => {
      const o = document.createElement("option");
      o.value = s.sessionId;
      o.textContent = s.sessionId + " [" + s.interpreter + " / " + s.state + " / pid=" + s.pid + "]";
      sel.appendChild(o);
    });
    if (!list.length){
      curSid = "";
      document.getElementById("sessBadge").textContent = "no active session";
      return;
    }
    curSid = list.some(s => s.sessionId === old) ? old : list[0].sessionId;
    sel.value = curSid;
    document.getElementById("lnkExportHtml").href = "/api/session/" + encodeURIComponent(curSid) + "/export.html";
    document.getElementById("lnkExportSp").href = "/api/session/" + encodeURIComponent(curSid) + "/export.speedscope.json";
    await refreshSnapshot();
  }catch(e){}
}
)AHKUI";

inline const char kPart4[] = R"AHKUI(
async function refreshSnapshot(){
  if (!curSid) return;
  try{
    const s = await apiGet("/api/session/" + encodeURIComponent(curSid) + "/snapshot");
    curSnap = s;
    const sum = s.summary || {};
    const badge = document.getElementById("sessBadge");
    badge.textContent = sum.sessionId + " • " + (sum.state || "?") + (sum.reason ? (" (" + sum.reason + ")") : "");
    badge.className = "badge " + (sum.state === "paused" ? "b-warn" : (sum.state === "crashed" ? "b-err" : "b-ok"));

    // Keys & Conflicts
    const cbox = document.getElementById("conflictsBox");
    const confs = s.conflicts || [];
    const hks = (s.hotkeys && s.hotkeys.hotkeys) || [];
    const hkHtml = hks.map(h =>
      '<span class="badge ' + (h.blocked ? "b-warn" : "b-ok") + '">' + esc(h.combo) +
      (h.blocked ? " [virtual]" : " [live]") + "</span>").join("");
    const cfHtml = confs.map(c => '<span class="badge b-err">' + esc(c.type + ": " + c.combo) + "</span>").join("");
    cbox.innerHTML = (hkHtml || '<span class="mut">No active OS hotkeys. </span>') + cfHtml;

    const kbox = document.getElementById("keyBox");
    const kevs = (s.keyHistory && s.keyHistory.events) || [];
    kbox.innerHTML = kevs.slice().reverse().map(e => {
      const cls = e.blocked ? "b-warn" : (e.synthetic ? "b-vio" : "b-ok");
      if (e.key && e.key !== "WH_KEYBOARD_LL" && e.key !== "WH_MOUSE_LL") lastKeyCombo = e.key;
      return '<div class="item"><span class="badge ' + cls + '">' + esc(e.kind) + '</span><b>' +
             esc(e.key || "") + '</b> <span class="mut">' + esc(e.source || "") + " " +
             esc(e.detail || "") + "</span></div>";
    }).join("") || '<div class="item mut">No key/hook events yet.</div>';

    // Dialogs & Memory GUIs
    const dlgs = s.dialogs || [];
    const guis = (s.guis && s.guis.windows) || [];
    const dbox = document.getElementById("dlgBox");
    const dHtml = dlgs.map((d,i) =>
      '<div class="item"><span class="badge b-warn">DIALOG #' + (i+1) + '</span>' +
      esc(d.formatted || ((d.title || "") + ": " + (d.raw || ""))) + "</div>").join("");
    const gHtml = guis.map(g =>
      '<div class="item"><span class="badge b-inf">GUI ' + esc(g.hwnd) + "</span><b>" +
      esc(g.title || "(untitled)") + '</b> <span class="mut">visible=' + esc(g.visible) +
      " shadow=" + esc(g.shadowHidden) + " controls=" + esc(g.controlCount) + "</span></div>").join("");
    dbox.innerHTML = (dHtml + gHtml) || '<div class="item mut">No suppressed dialogs or memory GUIs.</div>';

    // Stack & Profiler Heatmap
    const sp = document.getElementById("stackProfBox");
    const frames = s.stack || [];
    const locals = s.vars || [];
    const hot = (s.profile && s.profile.hotspots) || [];
    const maxH = hot.reduce((m,r)=>Math.max(m, Number(r.hits||1)), 1);
    let spHtml = frames.map(f =>
      '<div class="item"><span class="badge b-inf">#' + f.level + '</span>' + esc(f.where || "") +
      ' <span class="mut">' + esc((f.file||"").split(/[\\/]/).pop() + ":" + f.line) + "</span></div>").join("");
    if (locals.length){
      spHtml += '<div class="item mut">Locals/Globals: ' +
        locals.slice(0,16).map(v => esc(v.name) + "=" + esc(v.value)).join(", ") + "</div>";
    }
    spHtml += hot.slice(0,25).map(r => {
      const pct = Math.max(3, Math.round((Number(r.hits||0)/maxH)*100));
      return '<div class="item"><div>' + esc((r.file||"").split(/[\\/]/).pop() + ":" + r.line) +
             ' <span class="mut">(' + r.hits + " hits, " + Number(r.exclusiveUs||0).toFixed(1) + 'us)</span></div>' +
             '<div class="bar-wrap"><div class="bar-fill" style="width:' + pct + '%"></div></div></div>';
    }).join("");
    sp.innerHTML = spHtml || '<div class="item mut">Pause for stack/vars, or enable trace for heatmap.</div>';

    // Timeline Scrubber
    const tl = s.timeline || {};
    tlEvents = tl.timeline || [];
    const sc = document.getElementById("tlScrub");
    sc.max = Math.max(0, tlEvents.length - 1);
    if (tlEvents.length) sc.value = tlEvents.length - 1;
    renderScrub(Number(sc.value));
    await refreshWatches();
  }catch(e){}
}

function renderScrub(idx){
  const pos = document.getElementById("tlPos");
  const info = document.getElementById("tlInfo");
  const srcBox = document.getElementById("tlSrc");
  if (!tlEvents.length){
    pos.textContent = "0/0";
    info.textContent = "No timeline events yet.";
    srcBox.innerHTML = "";
    return;
  }
  const i = Math.max(0, Math.min(tlEvents.length - 1, idx));
  const e = tlEvents[i];
  pos.textContent = (i + 1) + "/" + tlEvents.length;
  info.textContent = "[" + (e.track||"") + "] " + Number(e.tsMs||0).toFixed(2) + "ms " +
                     (e.label||"") + (e.detail ? (" — " + e.detail) : "");
  const srcs = (curSnap && curSnap.timeline && curSnap.timeline.sources) || {};
  const f = e.file || Object.keys(srcs)[0] || "";
  const lines = srcs[f] || [];
  srcBox.innerHTML = lines.map((ln, li) =>
    '<div class="code-line' + ((li+1)===e.line ? " cur" : "") + '"><span class="ln">' + (li+1) +
    "</span><span>" + esc(ln) + "</span></div>").join("");
  const curEl = srcBox.querySelector(".cur");
  if (curEl) curEl.scrollIntoView({block:"center"});
}
)AHKUI";

inline const char kPart5[] = R"AHKUI(
async function refreshWatches(){
  const wb = document.getElementById("watchBox");
  if (!curSid || !watches.length){ wb.innerHTML = ""; return; }
  const rows = await Promise.all(watches.map(async (expr, idx) => {
    const r = await callTool("eval", {session_id: curSid, expr});
    const val = r.ok ? (typeof r.value === "object" ? JSON.stringify(r.value) : String(r.value)) : ("err: " + (r.error||"?"));
    return '<span class="badge b-vio" style="cursor:pointer" data-widx="' + idx + '" title="Click to remove">' +
           esc(expr) + " = " + esc(val) + " ×</span>";
  }));
  wb.innerHTML = rows.join(" ");
  wb.querySelectorAll("[data-widx]").forEach(el => {
    el.onclick = () => { watches.splice(Number(el.dataset.widx), 1); refreshWatches(); };
  });
}

function logRepl(txt){
  const box = document.getElementById("replOut");
  box.textContent += txt + "\n";
  box.scrollTop = box.scrollHeight;
}

async function evalRepl(expr){
  if (!expr) return;
  if (!curSid){ logRepl("! No active session."); return; }
  const r = await callTool("eval", {session_id: curSid, expr, depth: 2});
  logRepl("> " + expr + "\n" + JSON.stringify(r, null, 2));
}

document.getElementById("sessSel").onchange = e => { curSid = e.target.value; refreshSnapshot(); };
document.getElementById("btnRefresh").onclick = () => refreshSessions(curSid);
document.getElementById("btnContinue").onclick = async () => { await callTool("debug_continue", {session_id: curSid, wait_ms: 500}); refreshSnapshot(); };
document.getElementById("btnPause").onclick = async () => { await callTool("debug_pause", {session_id: curSid}); refreshSnapshot(); };
document.getElementById("btnStepOver").onclick = async () => { await callTool("debug_step", {session_id: curSid, mode:"over"}); refreshSnapshot(); };
document.getElementById("btnStepIn").onclick = async () => { await callTool("debug_step", {session_id: curSid, mode:"into"}); refreshSnapshot(); };
document.getElementById("btnStepOut").onclick = async () => { await callTool("debug_step", {session_id: curSid, mode:"out"}); refreshSnapshot(); };
document.getElementById("btnDetach").onclick = async () => { await callTool("debug_detach", {session_id: curSid}); refreshSessions(); };
document.getElementById("btnTerm").onclick = async () => { await callTool("debug_terminate", {session_id: curSid}); refreshSessions(); };

document.getElementById("btnDisHooks").onclick = async () => { await callTool("key_history", {session_id: curSid, action:"toggle_hooks", enabled:false}); refreshSnapshot(); };
document.getElementById("btnEnHooks").onclick = async () => { await callTool("key_history", {session_id: curSid, action:"toggle_hooks", enabled:true}); refreshSnapshot(); };
document.getElementById("btnReclaimHooks").onclick = async () => { await callTool("key_history", {session_id: curSid, action:"reclaim_hooks"}); refreshSnapshot(); };
document.getElementById("btnReplayKey").onclick = async () => {
  await callTool("key_history", {session_id: curSid, action:"dispatch", key: lastKeyCombo, event:"press"});
  refreshSnapshot();
};

document.getElementById("btnGuiShow").onclick = async () => { await callTool("gui_render", {session_id: curSid, action:"show"}); refreshSnapshot(); };
document.getElementById("btnGuiHide").onclick = async () => { await callTool("gui_render", {session_id: curSid, action:"hide"}); refreshSnapshot(); };

document.getElementById("btnAddWatch").onclick = () => {
  const v = document.getElementById("watchInput").value.trim();
  if (v && !watches.includes(v)){ watches.push(v); document.getElementById("watchInput").value = ""; refreshWatches(); }
};
document.getElementById("tlScrub").oninput = e => renderScrub(Number(e.target.value));
document.getElementById("btnSnap").onclick = async () => {
  await callTool("timeline_read", {session_id: curSid, capture_snapshot: true});
  refreshSnapshot();
};
document.getElementById("btnLast200").onclick = () => {
  if (!tlEvents.length) return;
  const maxT = Number(tlEvents[tlEvents.length - 1].tsMs || 0);
  const idx = tlEvents.findIndex(e => Number(e.tsMs || 0) >= maxT - 200);
  if (idx >= 0){ document.getElementById("tlScrub").value = idx; renderScrub(idx); }
};

document.getElementById("btnEval").onclick = () => {
  const inp = document.getElementById("replIn");
  const v = inp.value.trim();
  if (!v) return;
  replHist.unshift(v); histIdx = -1;
  evalRepl(v);
  inp.value = "";
};
document.getElementById("replIn").onkeydown = e => {
  if (e.key === "Enter"){ document.getElementById("btnEval").click(); }
  else if (e.key === "ArrowUp" && replHist.length){ histIdx = Math.min(replHist.length-1, histIdx+1); e.target.value = replHist[histIdx]; }
  else if (e.key === "ArrowDown"){ histIdx = Math.max(-1, histIdx-1); e.target.value = histIdx>=0 ? replHist[histIdx] : ""; }
};
document.querySelectorAll(".qtest").forEach(b => { b.onclick = () => evalRepl(b.dataset.expr); });
document.getElementById("btnDispatchKey").onclick = async () => {
  const k = document.getElementById("keyCombo").value.trim();
  const s = document.getElementById("injSrc").value;
  if (!k || !curSid) return;
  const r = await callTool("key_history", {session_id: curSid, action:"dispatch", key:k, source:s, event:"press"});
  logRepl("[load " + k + "] " + JSON.stringify(r));
  refreshSnapshot();
};

const lModal = document.getElementById("launchModal");
document.getElementById("btnLaunchDlg").onclick = () => lModal.classList.add("open");
document.getElementById("btnLaunchCancel").onclick = () => lModal.classList.remove("open");
document.getElementById("btnLaunchGo").onclick = async () => {
  const f = document.getElementById("lnFile").value.trim();
  const args = {
    interpreter: document.getElementById("lnInterp").value,
    stop_on_entry: document.getElementById("lnStop").checked,
    headless: document.getElementById("lnHeadless").checked,
    block_hooks: document.getElementById("lnBlockHooks").checked,
    trace: document.getElementById("lnTrace").checked,
    suppress_dialogs: true
  };
  if (f) args.file = f; else args.source = document.getElementById("lnSrc").value;
  const r = await callTool("debug_launch", args);
  lModal.classList.remove("open");
  logRepl("[launch] " + JSON.stringify(r));
  refreshSessions(r.sessionId || "");
};

const aModal = document.getElementById("attachModal");
document.getElementById("btnAttachCancel").onclick = () => aModal.classList.remove("open");
document.getElementById("btnAttachDlg").onclick = async () => {
  aModal.classList.add("open");
  const r = await callTool("debug_processes", {});
  const box = document.getElementById("procList");
  const ps = r.processes || [];
  box.innerHTML = ps.map(p =>
    '<div class="item row" style="justify-content:space-between"><span><b>' + esc(p.name) +
    "</b> PID " + p.pid + " (" + p.bits + '-bit) <span class="mut">' + esc(p.windowTitle || p.path || "") +
    '</span></span><button class="acc" data-pid="' + p.pid + '">Attach</button></div>').join("") ||
    '<div class="item mut">No external AutoHotkey processes found.</div>';
  box.querySelectorAll("[data-pid]").forEach(btn => {
    btn.onclick = async () => {
      const ar = await callTool("debug_attach", {pid: Number(btn.dataset.pid), pause_on_attach: true, trace: true});
      aModal.classList.remove("open");
      logRepl("[attach] " + JSON.stringify(ar));
      refreshSessions(ar.sessionId || "");
    };
  });
};

function connectSse(){
  const es = new EventSource("/api/events");
  const el = document.getElementById("sseStatus");
  es.onopen = () => { el.innerHTML = '<span class="led"></span>SSE Live'; };
  es.onerror = () => { el.innerHTML = '<span class="led off"></span>SSE Reconnecting'; };
  ["session_created","stopped","continued","dialog","crash","watchpoint","logpoint","exited","terminated","detached"].forEach(t => {
    es.addEventListener(t, ev => {
      if (t === "session_created" || t === "exited" || t === "terminated" || t === "detached") refreshSessions(curSid);
      else refreshSnapshot();
    });
  });
  es.addEventListener("output", ev => {
    try { const d = JSON.parse(ev.data); if (d.text) logRepl("[" + (d.category||"out") + "] " + d.text.trimEnd()); } catch(_){}
  });
  es.addEventListener("theme", ev => {
    try {
      const d = JSON.parse(ev.data);
      if (d.theme && window.__ahkApplyTheme){
        const t = window.__ahkApplyTheme(d.theme, true);
        const sel = document.getElementById("themeSel");
        if (sel && sel.value !== t.id) sel.value = t.id;
      }
    } catch(_){}
  });
}

(async function boot(){
  if (window.__ahkInitTheme){
    window.__ahkInitTheme(document.getElementById("themeSel"), function(t, byUser){
      if (!byUser) return;
      fetch("/api/theme", {
        method:"POST",
        headers:{"Content-Type":"application/json","X-AHK-Token":TOKEN},
        body:JSON.stringify({theme:t.id})
      }).catch(()=>{});
    });
  }
  try {
    const info = await apiGet("/api/info");
    document.getElementById("hubMeta").textContent =
      " | hub pid=" + (info.pid||"?") + (info.dapRunning ? (" | DAP :" + info.dapPort) : "");
  } catch(_){}
  await refreshSessions();
  connectSse();
  setInterval(() => { if (curSid) refreshWatches(); }, 2500);
})();
})();
</script>
</body>
</html>
)AHKUI";

inline std::string BuildWebUiHtml(const std::string &token, const std::string &monitor_theme = std::string())
{
    std::string html;
    html.reserve(sizeof(kPart1) + sizeof(ui_themes::kThemesCss) + sizeof(kPart1b) + sizeof(kPart2) +
                 sizeof(ui_themes::kThemesJs) + sizeof(kPart3) + sizeof(kPart4) + sizeof(kPart5) + 640);
    html.append(ui_themes::HtmlOpeningTag(monitor_theme));
    html.append(kPart1);
    html.append(ui_themes::kThemesCss);
    html.append(kPart1b);
    html.append("<script>window.__AHK_TOKEN__=");
    html.append(json::Dump(json::Value::String(token)));
    html.append(";window.__AHK_MONITOR_THEME__=");
    html.append(json::Dump(json::Value::String(ui_themes::NormalizeKnownTheme(monitor_theme))));
    html.append(";</script>\n");
    html.append(kPart2);
    html.append("<script>");
    html.append(ui_themes::kThemesJs);
    html.append("</script>\n");
    html.append(kPart3);
    html.append(kPart4);
    html.append(kPart5);
    return html;
}

} // namespace web_ui_detail
} // namespace hub
