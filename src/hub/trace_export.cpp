// Unified Time-Travel Timeline & self-contained HTML / Speedscope exporter for ahk-mcp.exe.

#include "trace_export.h"
#include "ui_themes.h"
#include "../common/encoding.h"

#include <algorithm>
#include <cstdio>
#include <map>
#include <set>
#include <utility>
#include <vector>

namespace hub {

namespace {

bool ReadSourceLinesBounded(const std::string &path_utf8, json::Value &out_lines)
{
    if (path_utf8.empty())
        return false;
    std::wstring wpath = enc::Utf8ToWide(path_utf8);
    HANDLE h = CreateFileW(wpath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    LARGE_INTEGER sz{};
    static const uint64_t kMaxSourceBytes = 512ULL * 1024;
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart < 0 || (uint64_t)sz.QuadPart > kMaxSourceBytes)
    {
        CloseHandle(h);
        return false;
    }
    std::string text((size_t)sz.QuadPart, '\0');
    DWORD rd = 0;
    bool ok = text.empty() || ReadFile(h, &text[0], (DWORD)text.size(), &rd, nullptr) != FALSE;
    CloseHandle(h);
    if (!ok)
        return false;
    text.resize((size_t)rd);
    if (text.size() >= 3 && (unsigned char)text[0] == 0xEF &&
        (unsigned char)text[1] == 0xBB && (unsigned char)text[2] == 0xBF)
    {
        text.erase(0, 3);
    }

    out_lines = json::Value::Array();
    size_t pos = 0;
    while (pos <= text.size())
    {
        size_t nl = text.find('\n', pos);
        std::string line = (nl == std::string::npos) ? text.substr(pos) : text.substr(pos, nl - pos);
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        out_lines.Push(json::Value::String(line));
        if (nl == std::string::npos)
            break;
        pos = nl + 1;
        if (pos == text.size())
            break;
    }
    return true;
}

void EnsureParentDirsW(const std::wstring &file_path)
{
    size_t pos = 0;
    while ((pos = file_path.find_first_of(L"\\/", pos)) != std::wstring::npos)
    {
        if (pos > 0)
        {
            std::wstring sub = file_path.substr(0, pos);
            if (!(sub.size() == 2 && sub[1] == L':'))
                CreateDirectoryW(sub.c_str(), nullptr);
        }
        ++pos;
    }
}

bool WriteUtf8File(const std::string &path_utf8, const std::string &content, std::string &out_err)
{
    if (path_utf8.empty())
    {
        out_err = "output_path cannot be empty";
        return false;
    }
    std::wstring wpath = enc::Utf8ToWide(path_utf8);
    EnsureParentDirsW(wpath);
    HANDLE h = CreateFileW(wpath.c_str(), GENERIC_WRITE, FILE_SHARE_READ,
                           nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
    {
        out_err = "could not create output file: " + path_utf8;
        return false;
    }
    size_t off = 0;
    bool ok = true;
    while (off < content.size())
    {
        DWORD want = (DWORD)std::min<size_t>(content.size() - off, 1024 * 1024);
        DWORD written = 0;
        if (!WriteFile(h, content.data() + off, want, &written, nullptr) || written == 0)
        {
            ok = false;
            break;
        }
        off += (size_t)written;
    }
    CloseHandle(h);
    if (!ok)
        out_err = "failed while writing output file: " + path_utf8;
    return ok;
}

std::string EscapeJsonForHtmlScript(const std::string &raw)
{
    std::string out;
    out.reserve(raw.size() + 32);
    for (size_t i = 0; i < raw.size(); ++i)
    {
        unsigned char c = (unsigned char)raw[i];
        if (c == '<' && i + 1 < raw.size() && raw[i + 1] == '/')
        {
            out += "<\\/";
            ++i;
            continue;
        }
        if (c == '<' && i + 1 < raw.size() && raw[i + 1] == '!')
        {
            out += "\\u003C!";
            ++i;
            continue;
        }
        if (c == 0xE2 && i + 2 < raw.size() && (unsigned char)raw[i + 1] == 0x80)
        {
            unsigned char b2 = (unsigned char)raw[i + 2];
            if (b2 == 0xA8)
            {
                out += "\\u2028";
                i += 2;
                continue;
            }
            if (b2 == 0xA9)
            {
                out += "\\u2029";
                i += 2;
                continue;
            }
        }
        out.push_back((char)c);
    }
    return out;
}

const char kHtmlPart1[] = R"AHKHTML(<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>AHK-MCP Time-Travel &amp; Trace Explorer</title>
<style>
)AHKHTML";

const char kHtmlPart1b[] = R"AHKHTML(
*{box-sizing:border-box}
body{margin:0;background:var(--bg);color:var(--fg);font:13px/1.45 ui-monospace,SFMono-Regular,Consolas,monospace}
header{display:flex;flex-wrap:wrap;gap:10px;align-items:center;justify-content:space-between;padding:10px 14px;background:var(--p1);border-bottom:1px solid var(--ln)}
.brand{font-weight:700;color:var(--acc);letter-spacing:.4px}
.meta{color:var(--mut);font-size:12px}
.controls{display:flex;flex-wrap:wrap;gap:8px;align-items:center;padding:10px 14px;background:var(--p2);border-bottom:1px solid var(--ln)}
button,select{background:var(--btn);color:var(--fg);border:1px solid var(--ln);border-radius:var(--rad-sm);padding:4px 9px;cursor:pointer;font:inherit}
button:hover{background:var(--btn-hov);border-color:var(--acc)}
button.active{background:var(--acc);color:var(--acc-fg);border-color:var(--acc);font-weight:700}
input[type=range]{flex:1;min-width:180px;accent-color:var(--acc)}
.grid{display:grid;grid-template-columns:1.15fr 1fr;gap:10px;padding:10px 14px}
@media(max-width:980px){.grid{grid-template-columns:1fr}}
.card{background:var(--p1);border:1px solid var(--ln);border-radius:var(--rad);display:flex;flex-direction:column;min-height:240px;overflow:hidden}
.card h3{margin:0;padding:7px 10px;background:var(--p2);border-bottom:1px solid var(--ln);font-size:12px;color:var(--mut);display:flex;justify-content:space-between;align-items:center}
.scroll{overflow:auto;max-height:360px}
.code-line{display:grid;grid-template-columns:52px 72px 1fr;gap:8px;padding:1px 8px;white-space:pre;border-left:3px solid transparent}
.code-line.cur{background:var(--cur-bg);border-left-color:var(--alert)}
.ln{color:var(--mut);text-align:right;user-select:none}
.ht{color:var(--ok);font-size:11px;text-align:right}
.ev-row{display:grid;grid-template-columns:64px 72px 74px 1fr;gap:8px;padding:4px 9px;border-bottom:1px solid var(--ln2);cursor:pointer;align-items:center}
.ev-row:hover{background:var(--row-hov)}
.ev-row.cur{background:var(--cur-bg);outline:1px solid var(--alert)}
.badge{padding:1px 5px;border-radius:var(--rad-sm);font-size:11px;text-align:center;font-weight:700}
.b-exec{background:rgba(56,189,248,.16);color:var(--inf)}
.b-win32{background:rgba(167,139,250,.18);color:var(--vio)}
.b-key{background:rgba(56,211,153,.16);color:var(--ok)}
.b-dialog{background:rgba(245,158,11,.18);color:var(--warn)}
.b-crash{background:rgba(239,68,68,.22);color:var(--err)}
.b-snapshot{background:rgba(255,123,41,.2);color:var(--acc)}
canvas{width:100%;height:170px;display:block;background:var(--oled)}
.row-info{padding:8px 10px;border-top:1px solid var(--ln);background:var(--p2);font-size:12px;white-space:pre-wrap;word-break:break-word}
.hot-row{display:grid;grid-template-columns:1fr 70px 80px;gap:8px;padding:4px 10px;border-bottom:1px solid var(--ln2)}
.bar-wrap{height:4px;background:var(--bar-bg);border-radius:var(--rad-sm);margin-top:3px;overflow:hidden}
.bar-fill{height:100%;background:var(--acc)}
</style>
</head>
<body>
)AHKHTML";

const char kHtmlPart2[] = R"AHKHTML(
<div class="eva-hazard"></div>
<header>
  <div>
    <span class="brand">AHK-MCP TIME-TRAVEL VIEWER</span>
    <span class="meta" id="metaLine"></span>
  </div>
  <div style="display:flex;gap:8px;align-items:center;flex-wrap:wrap">
    <span class="meta" id="statsLine"></span>
    <select id="themeSel" title="Switch UI theme (ahk-mcp-monitor palettes)"></select>
  </div>
</header>
<div class="controls">
  <button id="btnPrev">&lt; Prev</button>
  <button id="btnPlay">Play</button>
  <button id="btnNext">Next &gt;</button>
  <input id="scrubber" type="range" min="0" max="0" value="0">
  <span class="meta" id="posLabel">0 / 0</span>
  <button id="btnCrash">Jump Crash / End</button>
  <button id="btnLast200">Last 200ms</button>
  <button id="btnAllTracks" class="active">All</button>
  <button class="trk" data-t="exec">Exec</button>
  <button class="trk" data-t="win32">Win32</button>
  <button class="trk" data-t="key">Key</button>
  <button class="trk" data-t="dialog">Dialog</button>
  <button class="trk" data-t="crash">Crash</button>
  <button class="trk" data-t="snapshot">Snap</button>
</div>
<div style="padding:10px 14px 0">
  <div class="card" style="min-height:190px">
    <h3><span>Execution &amp; Flame Timeline (click to scrub)</span><span id="canvasTip" class="meta"></span></h3>
    <canvas id="flame"></canvas>
    <div class="row-info" id="curDetail">Select any timeline event to inspect state.</div>
  </div>
</div>
<div class="grid">
  <div class="card">
    <h3><span>Timeline Events</span><span id="evCount" class="meta"></span></h3>
    <div id="evList" class="scroll"></div>
  </div>
  <div class="card">
    <h3><span>Source Code Viewer</span><select id="fileSel" style="max-width:340px"></select></h3>
    <div id="srcView" class="scroll"></div>
  </div>
  <div class="card">
    <h3><span>Profiler Hotspots</span><span class="meta">hits / us</span></h3>
    <div id="hotView" class="scroll"></div>
  </div>
  <div class="card">
    <h3><span>Captured Dialogs, Keys &amp; Snapshots</span><span class="meta" id="auxCount"></span></h3>
    <div id="auxView" class="scroll"></div>
  </div>
</div>
)AHKHTML";

const char kHtmlPart3[] = R"AHKHTML(
<script>
(function(){
const B = window.__AHK_TRACE__;
const allEvents = Array.isArray(B.timeline) ? B.timeline : [];
const sources = B.sources || {};
const prof = B.profile || {};
const dialogs = Array.isArray(B.dialogs) ? B.dialogs : [];
const snapshots = Array.isArray(B.snapshots) ? B.snapshots : [];
const sum = B.session || {};
document.getElementById('metaLine').textContent =
  ' | session=' + (sum.sessionId || '?') + ' interp=' + (sum.interpreter || '?') + ' pid=' + (sum.pid || '?');
document.getElementById('statsLine').textContent =
  'events=' + allEvents.length + ' dialogs=' + dialogs.length + ' snapshots=' + snapshots.length;

const lineHeat = {};
const hotEntries = (prof.hotspots || prof.topLines || []);
hotEntries.forEach(h => {
  if (h && h.file && h.line) lineHeat[h.file + ':' + h.line] = h;
});

let viewEvents = allEvents.slice();
let activeTrack = 'all';
let curIdx = viewEvents.length ? viewEvents.length - 1 : 0;
let playing = false;
let playTimer = null;

const scrubber = document.getElementById('scrubber');
const fileSel = document.getElementById('fileSel');
Object.keys(sources).forEach(f => {
  const opt = document.createElement('option');
  opt.value = f; opt.textContent = f; fileSel.appendChild(opt);
});

function esc(s){
  return String(s == null ? '' : s).replace(/&/g,'&amp;').replace(/</g,'&lt;').replace(/>/g,'&gt;');
}

function renderSource(targetFile, targetLine){
  const f = (targetFile && sources[targetFile]) ? targetFile : (fileSel.value || Object.keys(sources)[0] || '');
  if (f && fileSel.value !== f) fileSel.value = f;
  const lines = sources[f] || [];
  const box = document.getElementById('srcView');
  if (!lines.length){ box.innerHTML = '<div style="padding:10px;color:#8b9bb0">Source lines unavailable.</div>'; return; }
  let html = '';
  for (let i = 0; i < lines.length; i++){
    const ln = i + 1;
    const h = lineHeat[f + ':' + ln];
    const ht = h ? ((h.hits||0) + 'x') : '';
    const cls = (ln === targetLine) ? 'code-line cur' : 'code-line';
    html += '<div class="' + cls + '" data-ln="' + ln + '"><span class="ln">' + ln +
            '</span><span class="ht">' + ht + '</span><span>' + esc(lines[i]) + '</span></div>';
  }
  box.innerHTML = html;
  const curEl = box.querySelector('.cur');
  if (curEl) curEl.scrollIntoView({block:'center'});
}

function applyFilter(mode){
  activeTrack = mode;
  let list = allEvents;
  if (mode === 'last200' && allEvents.length){
    const maxTs = Number(allEvents[allEvents.length - 1].tsMs || 0);
    list = allEvents.filter(e => Number(e.tsMs || 0) >= maxTs - 200);
  } else if (mode !== 'all'){
    list = allEvents.filter(e => e.track === mode);
  }
  viewEvents = list;
  curIdx = Math.min(curIdx, Math.max(0, viewEvents.length - 1));
  renderEvents();
  selectIdx(curIdx);
}

function renderEvents(){
  scrubber.max = Math.max(0, viewEvents.length - 1);
  scrubber.value = curIdx;
  document.getElementById('evCount').textContent = viewEvents.length + ' shown';
  const list = document.getElementById('evList');
  let html = '';
  for (let i = 0; i < viewEvents.length; i++){
    const e = viewEvents[i];
    const t = e.track || 'exec';
    const ts = Number(e.tsMs || 0).toFixed(2) + 'ms';
    const loc = e.line ? ('L' + e.line) : '';
    html += '<div class="ev-row' + (i===curIdx?' cur':'') + '" data-idx="' + i + '">' +
            '<span>' + ts + '</span>' +
            '<span class="badge b-' + esc(t) + '">' + esc(t) + '</span>' +
            '<span class="meta">' + esc(loc) + '</span>' +
            '<span>' + esc(e.label || e.kind || '') + (e.detail ? ' — ' + esc(e.detail) : '') + '</span></div>';
  }
  list.innerHTML = html || '<div style="padding:10px;color:#8b9bb0">No events.</div>';
  list.querySelectorAll('.ev-row').forEach(el => {
    el.onclick = () => selectIdx(Number(el.dataset.idx));
  });
}

function drawCanvas(){
  const cv = document.getElementById('flame');
  const rect = cv.getBoundingClientRect();
  cv.width = Math.max(320, Math.floor(rect.width));
  cv.height = 170;
  const ctx = cv.getContext('2d');
  const cs = getComputedStyle(document.documentElement);
  const cvGet = (k, fb) => (cs.getPropertyValue(k) || '').trim() || fb;
  ctx.fillStyle = cvGet('--oled', '#050304');
  ctx.fillRect(0, 0, cv.width, cv.height);
  if (!viewEvents.length) return;
  const n = viewEvents.length;
  const col = {
    exec: cvGet('--inf', '#4c96ff'),
    win32: cvGet('--vio', '#55f0b1'),
    key: cvGet('--ok', '#5ee39b'),
    dialog: cvGet('--warn', '#f08724'),
    crash: cvGet('--err', '#ff2218'),
    snapshot: cvGet('--acc', '#f08724')
  };
  const maxD = Math.max(4, viewEvents.reduce((m,e)=>Math.max(m, Number(e.depth||0)), 1));
  for (let i = 0; i < n; i++){
    const e = viewEvents[i];
    const x = Math.floor((i / n) * cv.width);
    const w = Math.max(2, Math.ceil(cv.width / n));
    const d = Math.min(maxD, Number(e.depth || 0));
    const bh = 14;
    const y = 14 + d * 18;
    ctx.fillStyle = col[e.track] || col.exec;
    ctx.fillRect(x, Math.min(cv.height - 20, y), w, bh);
  }
  const cx = Math.floor(((curIdx + 0.5) / n) * cv.width);
  ctx.strokeStyle = cvGet('--alert', '#ff2218');
  ctx.lineWidth = 2;
  ctx.beginPath(); ctx.moveTo(cx, 0); ctx.lineTo(cx, cv.height); ctx.stroke();
}
)AHKHTML";

const char kHtmlPart4[] = R"AHKHTML(
function selectIdx(idx){
  if (!viewEvents.length){
    document.getElementById('posLabel').textContent = '0 / 0';
    drawCanvas();
    return;
  }
  curIdx = Math.max(0, Math.min(viewEvents.length - 1, idx));
  scrubber.value = curIdx;
  document.getElementById('posLabel').textContent = (curIdx + 1) + ' / ' + viewEvents.length;
  const rows = document.querySelectorAll('#evList .ev-row');
  rows.forEach((r, i) => r.classList.toggle('cur', i === curIdx));
  if (rows[curIdx]) rows[curIdx].scrollIntoView({block:'nearest'});
  const e = viewEvents[curIdx];
  document.getElementById('curDetail').textContent = JSON.stringify(e, null, 2);
  renderSource(e.file, Number(e.line || 0));
  drawCanvas();
}

function renderHotspots(){
  const hv = document.getElementById('hotView');
  const rows = hotEntries.length ? hotEntries : (prof.callHotspots || prof.topFunctions || []);
  const maxHits = rows.reduce((m,r)=>Math.max(m, Number(r.hits||r.calls||1)), 1);
  let html = '';
  rows.slice(0, 60).forEach(r => {
    const label = (r.file ? r.file.split(/[\\/]/).pop() + ':' + (r.line||r.entryLine||'') : (r.name || 'item'));
    const hits = Number(r.hits || r.calls || 0);
    const us = Number(r.exclusiveUs || r.us || r.inclusiveUs || 0).toFixed(1);
    const pct = Math.max(2, Math.round((hits / maxHits) * 100));
    html += '<div class="hot-row"><div><div>' + esc(label) + '</div><div class="bar-wrap"><div class="bar-fill" style="width:' + pct + '%"></div></div></div>' +
            '<span class="ht">' + hits + '</span><span class="meta">' + us + 'us</span></div>';
  });
  hv.innerHTML = html || '<div style="padding:10px;color:#8b9bb0">No profiler data captured.</div>';
}

function renderAux(){
  const av = document.getElementById('auxView');
  const parts = [];
  if (B.crashReport) parts.push('[CRASH] ' + JSON.stringify(B.crashReport));
  dialogs.forEach((d,i) => parts.push('[DIALOG #' + (i+1) + '] ' + (d.formatted || d.raw || JSON.stringify(d))));
  snapshots.forEach((s,i) => parts.push('[SNAPSHOT #' + (i+1) + '] ' + JSON.stringify(s)));
  document.getElementById('auxCount').textContent = parts.length + ' items';
  av.innerHTML = parts.map(p => '<div style="padding:6px 10px;border-bottom:1px solid var(--ln2);white-space:pre-wrap">' + esc(p) + '</div>').join('') ||
                 '<div style="padding:10px;color:var(--mut)">No dialogs, crashes or snapshots.</div>';
}

scrubber.oninput = () => selectIdx(Number(scrubber.value));
fileSel.onchange = () => renderSource(fileSel.value, 0);
document.getElementById('btnPrev').onclick = () => selectIdx(curIdx - 1);
document.getElementById('btnNext').onclick = () => selectIdx(curIdx + 1);
document.getElementById('btnPlay').onclick = () => {
  playing = !playing;
  document.getElementById('btnPlay').textContent = playing ? 'Pause' : 'Play';
  if (playTimer) clearInterval(playTimer);
  if (playing){
    playTimer = setInterval(() => {
      if (curIdx + 1 >= viewEvents.length){
        playing = false; clearInterval(playTimer);
        document.getElementById('btnPlay').textContent = 'Play';
        return;
      }
      selectIdx(curIdx + 1);
    }, 120);
  }
};
document.getElementById('btnCrash').onclick = () => {
  const cidx = viewEvents.findIndex(e => e.track === 'crash');
  selectIdx(cidx >= 0 ? cidx : Math.max(0, viewEvents.length - 1));
};
document.getElementById('btnLast200').onclick = () => applyFilter('last200');
document.getElementById('btnAllTracks').onclick = () => applyFilter('all');
document.querySelectorAll('.trk').forEach(b => { b.onclick = () => applyFilter(b.dataset.t); });
document.getElementById('flame').onclick = (ev) => {
  if (!viewEvents.length) return;
  const r = ev.target.getBoundingClientRect();
  const ratio = Math.max(0, Math.min(1, (ev.clientX - r.left) / Math.max(1, r.width)));
  selectIdx(Math.floor(ratio * (viewEvents.length - 1)));
};
window.onresize = drawCanvas;
if (window.__ahkInitTheme) window.__ahkInitTheme(document.getElementById('themeSel'), drawCanvas);
renderHotspots();
renderAux();
applyFilter('all');
})();
</script>
</body>
</html>
)AHKHTML";

struct TimelineItem {
    double ts_ms = 0.0;
    uint64_t seq = 0;
    std::string track;
    std::string kind;
    std::string label;
    std::string file;
    int64_t line = 0;
    int64_t depth = 0;
    std::string detail;
    json::Value raw;
};

} // namespace

json::Value BuildUnifiedTimeline(const std::shared_ptr<DebugSession> &s,
                                 int64_t last_ms,
                                 size_t max_events,
                                 bool include_sources)
{
    if (!s)
    {
        json::Value err = json::Value::Object();
        err.Set("ok", json::Value::Bool(false));
        err.Set("error", json::Value::String("null debug session"));
        return err;
    }

    json::Value summary = s->SnapshotSummary();
    json::Value trace_doc = json::Value::Null();
    json::Value prof_doc = json::Value::Null();
    json::Value kh_doc = json::Value::Null();

    // Try live agent RPC first; fallback cleanly to final captured payloads on exit.
    {
        json::Value cmd = json::Value::Object();
        cmd.Set("cmd", json::Value::String("trace_read"));
        cmd.Set("sinceSeq", json::Value::Int(0));
        cmd.Set("maxEvents", json::Value::Int((int64_t)std::max<size_t>(1, max_events)));
        json::Value rep;
        if (s->PayloadRpc(cmd, rep, 2000) && rep.find("ok") && rep.find("ok")->AsBool(false))
            trace_doc = std::move(rep);
    }
    {
        json::Value cmd = json::Value::Object();
        cmd.Set("cmd", json::Value::String("profile_get"));
        json::Value rep;
        if (s->PayloadRpc(cmd, rep, 2000) && rep.find("ok") && rep.find("ok")->AsBool(false))
            prof_doc = std::move(rep);
    }
    {
        json::Value cmd = json::Value::Object();
        cmd.Set("cmd", json::Value::String("key_history"));
        cmd.Set("action", json::Value::String("read"));
        cmd.Set("sinceSeq", json::Value::Int(0));
        cmd.Set("maxEvents", json::Value::Int(500));
        json::Value rep;
        if (s->PayloadRpc(cmd, rep, 2000) && rep.find("ok") && rep.find("ok")->AsBool(false))
            kh_doc = std::move(rep);
    }

    std::vector<json::Value> dialogs;
    std::vector<json::Value> snapshots;
    json::Value crash_rep = json::Value::Null();
    std::string main_script = enc::WideToUtf8(s->script_path);
    {
        std::lock_guard<std::mutex> lock(s->mu);
        if (trace_doc.IsNull() && !s->final_trace.IsNull())
            trace_doc = s->final_trace;
        if (prof_doc.IsNull() && !s->final_profile.IsNull())
            prof_doc = s->final_profile;
        if (kh_doc.IsNull() && !s->final_key_history.IsNull())
            kh_doc = s->final_key_history;
        dialogs = s->dialogs;
        snapshots = s->timeline_snapshots;
        crash_rep = s->crash_report;
    }

    std::vector<TimelineItem> items;
    std::set<std::string> source_files;
    if (!main_script.empty())
        source_files.insert(main_script);

    double max_trace_ms = 0.0;
    if (!trace_doc.IsNull())
    {
        if (const json::Value *farr = trace_doc.find("files"))
            for (const auto &fv : farr->items)
                if (fv.IsString() && !fv.AsString().empty())
                    source_files.insert(fv.AsString());

        if (const json::Value *evs = trace_doc.find("events"))
        {
            for (const auto &ev : evs->items)
            {
                TimelineItem it;
                it.seq = (uint64_t)(ev.find("seq") ? ev.find("seq")->AsInt64(0) : 0);
                double t_us = ev.find("tUs") ? ev.find("tUs")->AsDouble(0.0) : 0.0;
                it.ts_ms = t_us / 1000.0;
                if (it.ts_ms > max_trace_ms)
                    max_trace_ms = it.ts_ms;
                it.kind = ev.find("kind") ? ev.find("kind")->AsString() : "line";
                it.track = (it.kind == "win32") ? "win32" : "exec";
                it.file = ev.find("file") ? ev.find("file")->AsString() : std::string();
                it.line = ev.find("line") ? ev.find("line")->AsInt64(0) : 0;
                it.depth = ev.find("depth") ? ev.find("depth")->AsInt64(0) : 0;
                if (!it.file.empty())
                    source_files.insert(it.file);

                if (it.kind == "win32")
                {
                    std::string api = ev.find("api") ? ev.find("api")->AsString() : "win32";
                    std::string args_s = ev.find("args") ? ev.find("args")->AsString() : std::string();
                    it.label = api;
                    it.detail = args_s;
                }
                else
                {
                    it.label = it.kind + (it.line > 0 ? (" L" + std::to_string(it.line)) : "");
                    if (const json::Value *mv = ev.find("message"))
                        it.detail = mv->AsString();
                }
                it.raw = ev;
                items.push_back(std::move(it));
            }
        }
    }

    if (!kh_doc.IsNull())
    {
        if (const json::Value *evs = kh_doc.find("events"))
        {
            for (const auto &ev : evs->items)
            {
                TimelineItem it;
                it.seq = (uint64_t)(ev.find("seq") ? ev.find("seq")->AsInt64(0) : 0);
                it.ts_ms = ev.find("elapsedMs") ? ev.find("elapsedMs")->AsDouble(0.0) : 0.0;
                if (it.ts_ms > max_trace_ms)
                    max_trace_ms = it.ts_ms;
                it.track = "key";
                it.kind = ev.find("kind") ? ev.find("kind")->AsString() : "key";
                std::string key = ev.find("key") ? ev.find("key")->AsString() : std::string();
                std::string src = ev.find("source") ? ev.find("source")->AsString() : std::string();
                it.label = it.kind + (key.empty() ? "" : (" " + key));
                it.detail = src;
                if (const json::Value *dv = ev.find("detail"))
                    if (!dv->AsString().empty())
                        it.detail += " (" + dv->AsString() + ")";
                it.raw = ev;
                items.push_back(std::move(it));
            }
        }
    }

    for (size_t i = 0; i < dialogs.size(); ++i)
    {
        TimelineItem it;
        it.seq = (uint64_t)(i + 1);
        it.ts_ms = max_trace_ms;
        it.track = "dialog";
        it.kind = "dialog";
        std::string title = dialogs[i].find("title") ? dialogs[i].find("title")->AsString() : "Dialog";
        std::string raw_txt = dialogs[i].find("raw") ? dialogs[i].find("raw")->AsString() : std::string();
        it.label = "Dialog: " + title;
        it.detail = raw_txt;
        it.raw = dialogs[i];
        items.push_back(std::move(it));
    }

    for (size_t i = 0; i < snapshots.size(); ++i)
    {
        TimelineItem it;
        it.seq = (uint64_t)(i + 1);
        it.ts_ms = max_trace_ms;
        it.track = "snapshot";
        it.kind = "snapshot";
        it.file = snapshots[i].find("file") ? snapshots[i].find("file")->AsString() : main_script;
        it.line = snapshots[i].find("line") ? snapshots[i].find("line")->AsInt64(0) : 0;
        it.label = "Snapshot #" + std::to_string(i + 1);
        if (const json::Value *rsn = snapshots[i].find("reason"))
            it.detail = rsn->AsString();
        it.raw = snapshots[i];
        items.push_back(std::move(it));
    }

    if (!crash_rep.IsNull() && crash_rep.IsObject())
    {
        TimelineItem it;
        it.seq = 999999;
        it.ts_ms = max_trace_ms + 0.001;
        it.track = "crash";
        it.kind = "crash";
        if (const json::Value *loc = crash_rep.find("ahkLocation"))
        {
            it.file = loc->find("file") ? loc->find("file")->AsString() : main_script;
            it.line = loc->find("line") ? loc->find("line")->AsInt64(0) : 0;
        }
        std::string code = crash_rep.find("code") ? crash_rep.find("code")->AsString() : "CRASH";
        std::string nm = crash_rep.find("name") ? crash_rep.find("name")->AsString() : std::string();
        it.label = code + (nm.empty() ? "" : (" " + nm));
        if (const json::Value *fl = crash_rep.find("faultLocation"))
            if (fl->find("module"))
                it.detail = fl->find("module")->AsString();
        it.raw = crash_rep;
        items.push_back(std::move(it));
    }

    std::stable_sort(items.begin(), items.end(), [](const TimelineItem &a, const TimelineItem &b) {
        if (a.ts_ms != b.ts_ms)
            return a.ts_ms < b.ts_ms;
        return a.seq < b.seq;
    });

    if (last_ms > 0 && !items.empty())
    {
        double cutoff = items.back().ts_ms - (double)last_ms;
        std::vector<TimelineItem> sliced;
        for (auto &it : items)
            if (it.ts_ms >= cutoff)
                sliced.push_back(std::move(it));
        items = std::move(sliced);
    }

    if (items.size() > max_events)
        items.erase(items.begin(), items.begin() + (ptrdiff_t)(items.size() - max_events));

    json::Value timeline_arr = json::Value::Array();
    for (const auto &it : items)
    {
        json::Value o = json::Value::Object();
        o.Set("seq", json::Value::Int((int64_t)it.seq));
        o.Set("tsMs", json::Value::Double(it.ts_ms));
        o.Set("track", json::Value::String(it.track));
        o.Set("kind", json::Value::String(it.kind));
        o.Set("label", json::Value::String(it.label));
        if (!it.file.empty()) o.Set("file", json::Value::String(it.file));
        if (it.line > 0) o.Set("line", json::Value::Int(it.line));
        if (it.depth > 0) o.Set("depth", json::Value::Int(it.depth));
        if (!it.detail.empty()) o.Set("detail", json::Value::String(it.detail));
        if (!it.raw.IsNull()) o.Set("raw", it.raw);
        timeline_arr.Push(std::move(o));
    }

    json::Value sources_obj = json::Value::Object();
    if (include_sources)
    {
        size_t loaded = 0;
        for (const std::string &f : source_files)
        {
            if (loaded >= 16)
                break;
            json::Value lines;
            if (ReadSourceLinesBounded(f, lines))
            {
                sources_obj.Set(f, std::move(lines));
                ++loaded;
            }
        }
    }

    json::Value dlgs_arr = json::Value::Array();
    dlgs_arr.items = std::move(dialogs);
    json::Value snaps_arr = json::Value::Array();
    snaps_arr.items = std::move(snapshots);

    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    out.Set("session", std::move(summary));
    out.Set("eventCount", json::Value::Int((int64_t)timeline_arr.items.size()));
    out.Set("timeline", std::move(timeline_arr));
    if (!prof_doc.IsNull()) out.Set("profile", prof_doc);
    if (!kh_doc.IsNull()) out.Set("keyHistory", kh_doc);
    out.Set("dialogs", std::move(dlgs_arr));
    out.Set("snapshots", std::move(snaps_arr));
    if (!crash_rep.IsNull()) out.Set("crashReport", crash_rep);
    if (include_sources) out.Set("sources", std::move(sources_obj));
    return out;
}

bool ExportTraceHtml(const json::Value &bundle,
                     const std::string &out_path,
                     std::string &out_html,
                     std::string &out_err)
{
    std::string dumped = EscapeJsonForHtmlScript(json::Dump(bundle));
    std::string mon_theme = ui_themes::ReadMonitorThemeSlug();
    out_html.clear();
    out_html.reserve(sizeof(kHtmlPart1) + sizeof(ui_themes::kThemesCss) + sizeof(kHtmlPart1b) + sizeof(kHtmlPart2) +
                     sizeof(ui_themes::kThemesJs) + sizeof(kHtmlPart3) + sizeof(kHtmlPart4) + dumped.size() + 384);
    out_html.append(ui_themes::HtmlOpeningTag(mon_theme));
    out_html.append(kHtmlPart1);
    out_html.append(ui_themes::kThemesCss);
    out_html.append(kHtmlPart1b);
    out_html.append(kHtmlPart2);
    out_html.append("<script>window.__AHK_MONITOR_THEME__=");
    out_html.append(json::Dump(json::Value::String(mon_theme)));
    out_html.append(";</script>\n<script>");
    out_html.append(ui_themes::kThemesJs);
    out_html.append("</script>\n");
    out_html.append("<script>window.__AHK_TRACE__=");
    out_html.append(dumped);
    out_html.append(";</script>\n");
    out_html.append(kHtmlPart3);
    out_html.append(kHtmlPart4);

    if (!out_path.empty())
        return WriteUtf8File(out_path, out_html, out_err);
    return true;
}

bool ExportTraceSpeedscope(const json::Value &bundle,
                           const std::string &out_path,
                           std::string &out_json,
                           std::string &out_err)
{
    json::Value frames = json::Value::Array();
    std::map<std::string, int64_t> frame_ids;
    auto intern_frame = [&](const std::string &name, const std::string &file, int64_t line) -> int64_t {
        std::string key = name + "|" + file + "|" + std::to_string(line);
        auto it = frame_ids.find(key);
        if (it != frame_ids.end())
            return it->second;
        int64_t idx = (int64_t)frames.items.size();
        json::Value f = json::Value::Object();
        f.Set("name", json::Value::String(name.empty() ? ("Line " + std::to_string(line)) : name));
        if (!file.empty()) f.Set("file", json::Value::String(file));
        if (line > 0) f.Set("line", json::Value::Int(line));
        frames.Push(std::move(f));
        frame_ids[key] = idx;
        return idx;
    };

    const json::Value *tl = bundle.find("timeline");
    json::Value evs = json::Value::Array();
    std::vector<int64_t> open_stack;
    double start_us = 0.0;
    double end_us = 1.0;
    bool have_t = false;
    bool saw_explicit_calls = false;

    if (tl && tl->IsArray())
    {
        for (const auto &it : tl->items)
        {
            std::string k = it.find("kind") ? it.find("kind")->AsString() : std::string();
            if (k == "call_enter" || k == "call_leave")
            {
                saw_explicit_calls = true;
                break;
            }
        }

        double last_us = 0.0;
        for (const auto &it : tl->items)
        {
            std::string tr = it.find("track") ? it.find("track")->AsString() : std::string();
            if (tr != "exec" && tr != "win32")
                continue;
            double t_us = (it.find("tsMs") ? it.find("tsMs")->AsDouble(0.0) : 0.0) * 1000.0;
            if (t_us < last_us)
                t_us = last_us;
            last_us = t_us;
            if (!have_t)
            {
                start_us = t_us;
                have_t = true;
            }
            end_us = std::max(end_us, t_us + 1.0);

            std::string k = it.find("kind") ? it.find("kind")->AsString() : std::string();
            std::string file = it.find("file") ? it.find("file")->AsString() : std::string();
            int64_t line = it.find("line") ? it.find("line")->AsInt64(0) : 0;
            std::string label = it.find("label") ? it.find("label")->AsString() : std::string();

            if (saw_explicit_calls)
            {
                if (k == "call_enter")
                {
                    int64_t fid = intern_frame(label, file, line);
                    json::Value e = json::Value::Object();
                    e.Set("type", json::Value::String("O"));
                    e.Set("frame", json::Value::Int(fid));
                    e.Set("at", json::Value::Double(t_us));
                    evs.Push(std::move(e));
                    open_stack.push_back(fid);
                }
                else if (k == "call_leave" && !open_stack.empty())
                {
                    int64_t fid = open_stack.back();
                    open_stack.pop_back();
                    json::Value e = json::Value::Object();
                    e.Set("type", json::Value::String("C"));
                    e.Set("frame", json::Value::Int(fid));
                    e.Set("at", json::Value::Double(t_us));
                    evs.Push(std::move(e));
                }
            }
            else
            {
                int64_t depth = std::max<int64_t>(0, it.find("depth") ? it.find("depth")->AsInt64(0) : 0);
                size_t want_open = (size_t)depth + 1;
                while (open_stack.size() >= want_open && !open_stack.empty())
                {
                    int64_t fid = open_stack.back();
                    open_stack.pop_back();
                    json::Value e = json::Value::Object();
                    e.Set("type", json::Value::String("C"));
                    e.Set("frame", json::Value::Int(fid));
                    e.Set("at", json::Value::Double(t_us));
                    evs.Push(std::move(e));
                }
                int64_t fid = intern_frame(label, file, line);
                json::Value e = json::Value::Object();
                e.Set("type", json::Value::String("O"));
                e.Set("frame", json::Value::Int(fid));
                e.Set("at", json::Value::Double(t_us));
                evs.Push(std::move(e));
                open_stack.push_back(fid);
            }
        }
    }

    while (!open_stack.empty())
    {
        int64_t fid = open_stack.back();
        open_stack.pop_back();
        json::Value e = json::Value::Object();
        e.Set("type", json::Value::String("C"));
        e.Set("frame", json::Value::Int(fid));
        e.Set("at", json::Value::Double(end_us));
        evs.Push(std::move(e));
    }

    std::string prof_name = "ahk-mcp trace";
    if (const json::Value *sess = bundle.find("session"))
    {
        std::string sid = sess->find("sessionId") ? sess->find("sessionId")->AsString() : std::string();
        std::string interp = sess->find("interpreter") ? sess->find("interpreter")->AsString() : std::string();
        if (!sid.empty())
            prof_name = sid + (interp.empty() ? "" : (" (" + interp + ")"));
    }

    json::Value prof = json::Value::Object();
    prof.Set("type", json::Value::String("evented"));
    prof.Set("name", json::Value::String(prof_name));
    prof.Set("unit", json::Value::String("microseconds"));
    prof.Set("startValue", json::Value::Double(start_us));
    prof.Set("endValue", json::Value::Double(end_us));
    prof.Set("events", std::move(evs));

    json::Value profiles = json::Value::Array();
    profiles.Push(std::move(prof));

    json::Value shared = json::Value::Object();
    shared.Set("frames", std::move(frames));

    json::Value root = json::Value::Object();
    root.Set("$schema", json::Value::String("https://www.speedscope.app/file-format-schema.json"));
    root.Set("version", json::Value::String("0.0.1"));
    root.Set("exporter", json::Value::String("ahk-mcp/2.0"));
    root.Set("name", json::Value::String(prof_name));
    root.Set("activeProfileIndex", json::Value::Int(0));
    root.Set("shared", std::move(shared));
    root.Set("profiles", std::move(profiles));

    out_json = json::Dump(root);
    if (!out_path.empty())
        return WriteUtf8File(out_path, out_json, out_err);
    return true;
}

} // namespace hub
