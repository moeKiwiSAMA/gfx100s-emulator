package com.github.nyabanban.fuji.emulator.runtime

import java.nio.charset.StandardCharsets
import java.time.Instant

/**
 * Generates a 100% self-contained single-file HTML/CSS/JS interactive performance report
 * powered by locally vendored permissive open-source visualization libraries (`d3` v7,
 * `d3-flame-graph` v4, and `Chart.js` v4) with zero runtime CDN or external network dependencies.
 *
 * Features:
 * - Authentic Brendan Gregg SVG Flame Graph (`d3-flame-graph`) with Bottom-Up Flame / Top-Down Icicle
 *   orientation toggle, deterministic warm Flame Palette vs Subsystem Color mode, smooth D3 click-to-zoom,
 *   clickable ancestor Breadcrumb Trail, live regex/substring search highlight + matched `%`, and rich
 *   floating dark studio tooltip (`Total %`, `Self %`, sample counts, estimated ms).
 * - `Chart.js` v4 interactive Speed Timeline (Actual Speed, Max Achievable Ceiling, 1.0x reference,
 *   plus click-on-chart to set `Since T0 -> Latest` or `[From .. To]` time-window slices!) and
 *   Tier 0 Pipeline Stage Breakdown chart.
 * - Time-Window Toolbar (`5s | 15s | 30s | 60s | 3m | All`, custom `Ns`, `Mark T0 -> Latest`, and
 *   interactive `[From .. To]` range selection) integrated seamlessly with Live HTTP Auto-Refresh.
 */
object ProfilerHtmlReport {
    private val d3Js: String by lazy { escapeInlineScriptTag(loadVendorResource("/profiler/vendor/d3.min.js")) }
    private val d3FlameGraphJs: String by lazy { escapeInlineScriptTag(loadVendorResource("/profiler/vendor/d3-flamegraph.min.js")) }
    private val d3FlameGraphCss: String by lazy { loadVendorResource("/profiler/vendor/d3-flamegraph.css") }
    private val chartJs: String by lazy { escapeInlineScriptTag(loadVendorResource("/profiler/vendor/chart.umd.min.js")) }

    private fun loadVendorResource(resourcePath: String): String {
        val stream = ProfilerHtmlReport::class.java.getResourceAsStream(resourcePath)
            ?: error("Missing bundled profiler vendor resource: $resourcePath")
        return stream.use { String(it.readAllBytes(), StandardCharsets.UTF_8) }
    }

    internal fun escapeInlineScriptTag(scriptText: String): String =
        scriptText.replace(Regex("(?i)</script"), "<\\\\/script")

    internal fun escapeForInlineScript(json: String): String =
        json.replace("</", "<\\/")
            .replace("<!--", "<\\!--")
            .replace("\u2028", "\\u2028")
            .replace("\u2029", "\\u2029")

    fun render(report: Map<String, Any?>, generatedAt: Instant = Instant.now()): String {
        val payload = linkedMapOf<String, Any?>(
            "generatedAtUtc" to generatedAt.toString(),
            "report" to report,
        )
        val rawJson = Formats.json.writeValueAsString(payload)
        val safeJson = escapeForInlineScript(rawJson)
        return HTML_TEMPLATE
            .replace("__VENDOR_FLAMEGRAPH_CSS__", d3FlameGraphCss)
            .replace("__VENDOR_D3_JS__", d3Js)
            .replace("__VENDOR_FLAMEGRAPH_JS__", d3FlameGraphJs)
            .replace("__VENDOR_CHART_JS__", chartJs)
            .replace("__FUJI_PROFILER_JSON__", safeJson)
    }

    private val HTML_TEMPLATE: String = """
<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>GFX100S Emulator — Interactive Pipeline &amp; Flame Graph Profiler</title>
<style>
__VENDOR_FLAMEGRAPH_CSS__
:root{
  --bg:#100f0f;--panel:#181717;--panel2:#212020;--border:#2f2d2d;--text:#ece9e5;--muted:#9f9a94;
  --green:#34d399;--sky:#60a5fa;--amber:#f59e0b;--red:#ef4444;--violet:#a78bfa;--teal:#2dd4bf;--pink:#f472b6;--gray:#64748b;
}
*{box-sizing:border-box}
body{margin:0;padding:18px 22px 48px;background:var(--bg);color:var(--text);font-family:ui-sans-serif,-apple-system,BlinkMacSystemFont,"Segoe UI",Roboto,Helvetica,Arial,sans-serif;font-size:13px;line-height:1.45}
code,.mono{font-family:ui-monospace,SFMono-Regular,Menlo,Consolas,monospace}
.wrap{max-width:1400px;margin:0 auto}
header{display:flex;flex-wrap:wrap;align-items:center;justify-content:space-between;gap:12px;padding-bottom:13px;border-bottom:1px solid var(--border);margin-bottom:12px}
h1{margin:0;font-size:19px;font-weight:650;letter-spacing:.2px}
.sub{color:var(--muted);font-size:12px;margin-top:2px}
.badges{display:flex;flex-wrap:wrap;gap:7px;align-items:center}
.badge{padding:3px 9px;border-radius:999px;font-size:11px;font-weight:600;border:1px solid var(--border);background:var(--panel2);color:var(--text)}
.badge.green{border-color:#1f5c43;background:#0f291e;color:var(--green)}
.badge.sky{border-color:#254d70;background:#122335;color:var(--sky)}
.badge.amber{border-color:#6b460a;background:#2b1e08;color:var(--amber)}
.badge.red{border-color:#6f1d1d;background:#2b1212;color:var(--red)}
.badge.magenta{border-color:#702459;background:#2e1026;color:#f0abfc}
.bar-strip{display:flex;flex-wrap:wrap;align-items:center;justify-content:space-between;gap:10px;background:var(--panel);border:1px solid var(--border);border-radius:10px;padding:9px 14px;margin-bottom:10px}
.live-grp{display:flex;flex-wrap:wrap;align-items:center;gap:7px}
.live-sep{width:1px;height:18px;background:var(--border);margin:0 3px}
.live-dot{display:inline-block;width:8px;height:8px;border-radius:50%;margin-right:6px;background:var(--gray)}
.live-dot.on{background:var(--green);box-shadow:0 0 8px rgba(52,211,153,.75)}
.live-dot.warn{background:var(--amber)}
label.chk{display:inline-flex;align-items:center;gap:5px;font-size:12px;color:var(--text);cursor:pointer;user-select:none}
label.chk input{accent-color:var(--sky);cursor:pointer}
select.sel,input.num-in{background:#0d0c0c;color:var(--text);border:1px solid var(--border);border-radius:6px;padding:4px 8px;font-size:12px}
input.num-in{width:64px;text-align:right;font-variant-numeric:tabular-nums}
select.sel:disabled,button.btn:disabled,input.num-in:disabled,label.chk.disabled{opacity:.45;cursor:not-allowed}
.kpis{display:grid;grid-template-columns:repeat(auto-fit,minmax(185px,1fr));gap:10px;margin:14px 0 16px}
.kpi{background:var(--panel);border:1px solid var(--border);border-radius:10px;padding:12px 14px}
.kpi.ceiling{border-color:#6b460a;background:linear-gradient(180deg,#231a0d 0%,var(--panel) 100%)}
.kpi.danger{border-color:#6f1d1d;background:linear-gradient(180deg,#2b1212 0%,var(--panel) 100%)}
.kpi .lbl{color:var(--muted);font-size:11px;text-transform:uppercase;letter-spacing:.5px}
.kpi .val{font-size:24px;font-weight:700;margin:3px 0 2px;font-variant-numeric:tabular-nums}
.kpi.ceiling .val{color:var(--amber)}
.kpi.danger .val{color:var(--red)}
.card.warn-border{border-color:#6b460a}
.card.danger-border{border-color:#6f1d1d}
.jit-kpis{display:grid;grid-template-columns:repeat(auto-fit,minmax(160px,1fr));gap:8px;margin-bottom:10px}
.jit-kpis .kpi{padding:9px 11px}
.jit-kpis .kpi .val{font-size:18px}
.kpi .hint{color:var(--muted);font-size:11.5px}
.grid2{display:grid;grid-template-columns:1fr 1fr;gap:14px;margin-bottom:14px}
.stage-layout{display:grid;grid-template-columns:minmax(260px,36%) 1fr;gap:16px;align-items:center}
@media(max-width:980px){.grid2,.stage-layout{grid-template-columns:1fr}}
.card{background:var(--panel);border:1px solid var(--border);border-radius:10px;padding:14px 16px;margin-bottom:14px}
.card-h{display:flex;flex-wrap:wrap;align-items:center;justify-content:space-between;gap:8px;margin-bottom:10px}
.card h2{margin:0;font-size:14px;font-weight:650}
.muted{color:var(--muted)}
.timeline-wrap{position:relative;width:100%;height:205px}
.stage-chart-wrap{position:relative;width:100%;height:225px}
.tip{position:fixed;pointer-events:none;z-index:9999;background:#09090b;border:1px solid #52525b;color:var(--text);padding:8px 11px;border-radius:7px;font-size:11.5px;box-shadow:0 10px 28px rgba(0,0,0,.68);display:none;max-width:490px;word-break:break-all;line-height:1.45}
table{width:100%;border-collapse:collapse;font-size:12px;font-variant-numeric:tabular-nums}
th,td{padding:6px 8px;border-bottom:1px solid #262424;text-align:left}
th{color:var(--muted);font-weight:600;user-select:none}
th.sort{cursor:pointer}
th.sort:hover{color:var(--text)}
td.num,th.num{text-align:right}
.bar-cell{width:24%;min-width:96px}
.bar-bg{width:100%;height:9px;background:#262424;border-radius:5px;overflow:hidden}
.bar-fill{height:100%;border-radius:5px}
.toolbar{display:flex;flex-wrap:wrap;gap:7px;align-items:center}
input[type=search]{background:#0d0c0c;color:var(--text);border:1px solid var(--border);border-radius:6px;padding:5px 9px;font-size:12px;min-width:210px}
input[type=search]:focus,input.num-in:focus{outline:1px solid var(--sky);border-color:var(--sky)}
button.btn{background:var(--panel2);color:var(--text);border:1px solid var(--border);border-radius:6px;padding:5px 10px;font-size:12px;cursor:pointer;transition:background .12s,border-color .12s}
button.btn:hover:not(:disabled){border-color:#57534e;background:#2a2828}
button.btn.active{border-color:var(--sky);background:#152638;color:var(--sky);font-weight:600}
button.btn.fire-active{border-color:#ea580c;background:#331809;color:#fb923c;font-weight:600}
button.btn.primary{border-color:#1f5c43;background:#0f291e;color:var(--green)}
button.btn.warn{border-color:#6b460a;background:#2b1e08;color:var(--amber)}
.pill-btn{padding:4px 9px;font-size:11.5px;border-radius:999px}
.crumbs{display:flex;flex-wrap:wrap;align-items:center;gap:4px;margin-bottom:8px;padding:6px 10px;background:#121111;border:1px solid #262424;border-radius:6px;font-size:11.5px;min-height:32px}
.crumb{color:var(--sky);cursor:pointer;padding:1px 5px;border-radius:4px;max-width:260px;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
.crumb:hover{background:#1b2c40;text-decoration:underline}
.crumb.current{color:var(--text);font-weight:600;cursor:default;text-decoration:none}
.crumb-sep{color:#6b7280;user-select:none}
.flame-wrap{position:relative;overflow-x:hidden;background:linear-gradient(180deg,#0c0b0b 0%,#131110 100%);border:1px solid var(--border);border-radius:8px;padding:10px 8px 6px;min-height:190px}
/* Authentic Brendan Gregg Flame Graph studio styling overrides */
.d3-flame-graph rect{stroke:rgba(15,14,14,.72);stroke-width:.85px;fill-opacity:.94;rx:2px;ry:2px;transition:fill-opacity .12s}
.d3-flame-graph rect:hover{stroke:#ffffff;stroke-width:1.2px;fill-opacity:1;cursor:pointer}
.d3-flame-graph-label{font-family:ui-monospace,SFMono-Regular,Menlo,Consolas,monospace;font-size:11.5px;font-weight:500;color:#16120e;padding:0 5px;line-height:19px;text-shadow:0 1px 0 rgba(255,255,255,.22)}
.d3-flame-graph .fade{opacity:.32 !important}
.tree-row{display:flex;align-items:center;gap:8px;padding:4px 6px;border-radius:5px;font-size:12px;border-bottom:1px solid #1d1c1c;cursor:pointer}
.tree-row:hover{background:#232121}
.tree-row.match{background:#2d1a2e}
.twisty{width:14px;display:inline-block;text-align:center;color:var(--muted);user-select:none}
.tree-name{flex:1;min-width:0;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
.tree-pct{width:128px;text-align:right;font-variant-numeric:tabular-nums;color:var(--muted)}
.tree-bar{width:96px;height:8px;background:#262424;border-radius:4px;overflow:hidden}
.empty{padding:22px;text-align:center;color:var(--muted);font-style:italic}
.pill-dot{display:inline-block;width:9px;height:9px;border-radius:50%;margin-right:6px;vertical-align:middle}
</style>
</head>
<body>
<div class="wrap">
  <header>
    <div>
      <h1>GFX100S Emulator — Interactive Pipeline &amp; Flame Graph Profiler</h1>
      <div class="sub" id="metaLine">Loading report…</div>
    </div>
    <div class="badges" id="headerBadges"></div>
  </header>

  <section class="bar-strip" id="liveControlBar">
    <div class="live-grp">
      <span class="badge" id="liveModeBadge"><span class="live-dot" id="liveDot"></span><span id="liveModeText">Checking mode…</span></span>
      <label class="chk" id="lblAutoRefresh"><input type="checkbox" id="chkAutoRefresh"> Auto-Refresh</label>
      <select class="sel" id="selRefreshInterval" title="Live polling interval">
        <option value="1000">1s</option>
        <option value="2000" selected>2s</option>
        <option value="5000">5s</option>
      </select>
      <button class="btn" id="btnPauseLive">Pause</button>
      <button class="btn" id="btnRefreshNow">Refresh Now</button>
      <span class="muted" id="livePollStatus" style="font-size:11.5px"></span>
    </div>
    <div class="live-grp">
      <label class="chk" id="lblSampleStacks" title="Capture JVM call stacks for Tier 2 Flame Graph &amp; Call Tree"><input type="checkbox" id="chkSampleStacks" checked> Tier 2 Stacks</label>
      <button class="btn primary" id="btnProfStart">Start Profiler</button>
      <button class="btn warn" id="btnProfStop">Stop Profiler</button>
      <button class="btn" id="btnProfReset">Reset</button>
    </div>
  </section>

  <section class="bar-strip" id="timeWindowBar">
    <div class="live-grp">
      <span class="muted" style="font-weight:600;font-size:11.5px;text-transform:uppercase;letter-spacing:.4px">Time Window:</span>
      <button class="btn pill-btn win-preset" data-w="5">5s</button>
      <button class="btn pill-btn win-preset" data-w="15">15s</button>
      <button class="btn pill-btn win-preset" data-w="30">30s</button>
      <button class="btn pill-btn win-preset" data-w="60">60s</button>
      <button class="btn pill-btn win-preset" data-w="180">3m</button>
      <button class="btn pill-btn win-preset active" data-w="all">All</button>
      <span class="live-sep"></span>
      <input type="number" class="num-in" id="inpCustomWinSec" min="1" max="300" placeholder="Sec" title="Custom rolling window (1..300 seconds)">
      <button class="btn" id="btnApplyCustomWin">Apply s</button>
    </div>
    <div class="live-grp">
      <button class="btn" id="btnMarkSinceNow" title="Lock T0 to right now and accumulate T0 -> Latest on each refresh">Mark T0 &rarr; Latest</button>
      <button class="btn" id="btnPickRangeChart" title="Click two points on the Speed Timeline chart below to inspect an exact [From .. To] slice">Pick [From..To] on Chart</button>
      <span class="badge sky" id="activeWindowChip">Window: All Session</span>
      <button class="btn" id="btnClearWindow" style="display:none;padding:3px 7px" title="Reset time window to All">&times;</button>
    </div>
  </section>

  <section class="kpis" id="kpiCards"></section>

  <section class="card">
    <div class="card-h">
      <h2>Live Emulation Speed Timeline (Actual vs Max Achievable Ceiling)</h2>
      <div class="muted" id="timelineHint" style="font-size:11.5px">
        Hover for exact telemetry &bull; Shift+Click chart to set T0 &rarr; Latest
      </div>
    </div>
    <div class="timeline-wrap"><canvas id="speedChart"></canvas></div>
  </section>

  <section class="card">
    <div class="card-h">
      <h2>Tier 0 — Always-On Pipeline Stage Breakdown (Zero-Lock Exclusive Time)</h2>
      <div class="muted" id="stageMeta"></div>
    </div>
    <div class="stage-layout">
      <div class="stage-chart-wrap"><canvas id="stageChart"></canvas></div>
      <div style="overflow-x:auto">
        <table id="stageTable">
          <thead>
            <tr>
              <th>Stage</th>
              <th class="bar-cell">Share</th>
              <th class="num">%</th>
              <th class="num">ms / s</th>
              <th class="num">Rate (Hz)</th>
              <th class="num">Avg (µs)</th>
              <th class="num">Max (µs)</th>
              <th class="num">Calls</th>
            </tr>
          </thead>
          <tbody></tbody>
        </table>
      </div>
    </div>
  </section>

  <div class="grid2">
    <section class="card">
      <div class="card-h">
        <h2>Tier 1 — Top 4 KiB MMIO Page Hotspots</h2>
        <input type="search" id="mmioSearch" placeholder="Filter device or 0xADDR…">
      </div>
      <div style="overflow-x:auto">
        <table id="mmioTable">
          <thead>
            <tr>
              <th class="sort" data-k="pageBase">Page</th>
              <th class="sort" data-k="device">Device</th>
              <th class="sort num" data-k="totalHits">Hits</th>
              <th class="sort num" data-k="reads">R</th>
              <th class="sort num" data-k="writes">W</th>
              <th class="sort num" data-k="totalMicros">Total (ms)</th>
              <th class="sort num" data-k="avgNanos">Avg (ns)</th>
            </tr>
          </thead>
          <tbody></tbody>
        </table>
      </div>
    </section>

    <section class="card">
      <div class="card-h">
        <h2>Tier 1 — Slice-Exit Reasons &amp; Deadline-Capping Devices</h2>
        <span class="muted" id="sliceMeta"></span>
      </div>
      <table id="exitTable" style="margin-bottom:12px">
        <thead><tr><th>Exit Reason</th><th class="bar-cell">Share</th><th class="num">Count</th><th class="num">%</th></tr></thead>
        <tbody></tbody>
      </table>
      <table id="capTable">
        <thead><tr><th>Top Slice-Capping Device (&lt;8192 insns)</th><th class="bar-cell">Share</th><th class="num">Caps</th><th class="num">%</th></tr></thead>
        <tbody></tbody>
      </table>
    </section>
  </div>

  <section class="card" id="jitCacheCard">
    <div class="card-h">
      <h2>Tier 1 — JIT Cache &amp; Fastmem Invalidations</h2>
      <div class="badges">
        <span class="badge" id="jitHealthBadge">Idle</span>
        <span class="muted" id="jitMeta" style="font-size:12px"></span>
      </div>
    </div>
    <div class="jit-kpis" id="jitKpis"></div>
    <table id="jitReasonTable">
      <thead>
        <tr>
          <th>ClearCache Reason</th>
          <th class="bar-cell">Share</th>
          <th class="num">Clears</th>
          <th class="num">%</th>
        </tr>
      </thead>
      <tbody></tbody>
    </table>
  </section>

  <section class="card">
    <div class="card-h">
      <h2>Tier 2 — Interactive D3 Flame Graph &amp; Call Tree</h2>
      <div class="toolbar">
        <button class="btn active" id="btnBoth">Split View</button>
        <button class="btn" id="btnFlame">Flame Only</button>
        <button class="btn" id="btnTree">Tree Only</button>
        <span class="live-sep"></span>
        <button class="btn fire-active" id="btnOrientFlame" title="Classic Brendan Gregg bottom-up flame silhouette">Flame &uarr;</button>
        <button class="btn" id="btnOrientIcicle" title="Top-down icicle stack layout">Icicle &darr;</button>
        <span class="live-sep"></span>
        <button class="btn fire-active" id="btnPaletteFire" title="Authentic warm red/orange/amber flame hash palette">Flame Palette</button>
        <button class="btn" id="btnPaletteSubsys" title="Color frames by emulator subsystem (CPU / ISP / VPU / Scaler / Render / MMIO)">By Subsystem</button>
        <span class="live-sep"></span>
        <input type="search" id="stackSearch" placeholder="Search / highlight frame…">
        <button class="btn" id="btnResetZoom">Reset Zoom</button>
        <span class="badge magenta" id="matchBadge" style="display:none"></span>
      </div>
    </div>
    <div id="flameSection">
      <div class="crumbs" id="flameBreadcrumbs"></div>
      <div class="flame-wrap" id="flameGraphHost">
        <div id="flameGraph"></div>
      </div>
    </div>
    <div id="treeSection" style="margin-top:14px">
      <div id="callTree"></div>
    </div>
  </section>
</div>
<div class="tip" id="tip"></div>
<script>__VENDOR_D3_JS__</script>
<script>__VENDOR_FLAMEGRAPH_JS__</script>
<script>__VENDOR_CHART_JS__</script>
<script id="fuji-profiler-data" type="application/json">__FUJI_PROFILER_JSON__</script>
<script>
(function(){
  const initialPayload = JSON.parse(document.getElementById('fuji-profiler-data').textContent);
  let R = initialPayload.report || {};
  let generatedAtLabel = initialPayload.generatedAtUtc || '';
  let timelineSeries = [];
  let mmioRows = [];
  let mmioSort = {k:'totalHits', dir:-1};
  let rootTree = {name:'root', totalSamples:0, selfSamples:0, children:[]};
  let searchQuery = '';
  const expanded = new Set(['root']);
  const tip = document.getElementById('tip');

  // Flame graph settings & state
  let flameInverted = false; // false = authentic bottom-up Flame, true = top-down Icicle
  let colorMode = 'flame';   // 'flame' | 'subsystem'
  let fgChart = null;
  let fgMounted = false;
  let currentZoomPath = ['root'];
  let latestFgRootTotal = 0;

  // Chart.js instances
  let speedChart = null;
  let stageChart = null;

  // Time-Window state (initialized from URL query or embedded report.window)
  const urlParams = new URLSearchParams(window.location.search || '');
  let windowState = initWindowState(urlParams, R.window);
  let rangePickStep = 0; // 0=off, 1=waiting start click, 2=waiting end click
  let rangePickFirstMs = null;

  const STAGE_COLORS = {
    CPU_JIT:'#34d399', ISP_CMOS:'#60a5fa', SCALER:'#2dd4bf', VPU:'#a78bfa',
    RENDER:'#f472b6', IO_AUDIO:'#f59e0b', MMIO_SCHED:'#f87171', PACER_IDLE:'#64748b'
  };

  function initWindowState(qp, repWin){
    if(qp.has('fromMs') && qp.has('toMs')){
      return {mode:'RANGE', fromMs:Number(qp.get('fromMs')), toMs:Number(qp.get('toMs'))};
    }
    if(qp.has('sinceMs')){
      return {mode:'SINCE_EPOCH', sinceMs:Number(qp.get('sinceMs'))};
    }
    if(qp.has('windowSec')){
      return {mode:'LAST_SECONDS', windowSec:Math.max(1, Math.min(300, Number(qp.get('windowSec'))||15))};
    }
    if(repWin && repWin.mode === 'LAST_SECONDS' && repWin.windowSec){
      return {mode:'LAST_SECONDS', windowSec:Number(repWin.windowSec)};
    }
    if(repWin && repWin.mode === 'SINCE_EPOCH' && repWin.sinceMs != null){
      return {mode:'SINCE_EPOCH', sinceMs:Number(repWin.sinceMs)};
    }
    if(repWin && repWin.mode === 'RANGE' && repWin.fromMs != null && repWin.toMs != null){
      return {mode:'RANGE', fromMs:Number(repWin.fromMs), toMs:Number(repWin.toMs)};
    }
    return {mode:'ALL'};
  }

  function buildWindowQueryString(ws){
    if(!ws || ws.mode === 'ALL') return 'window=all';
    if(ws.mode === 'LAST_SECONDS') return 'windowSec=' + Math.max(1, Math.min(300, Math.round(ws.windowSec||15)));
    if(ws.mode === 'SINCE_EPOCH') return 'sinceMs=' + Math.round(ws.sinceMs||0);
    if(ws.mode === 'RANGE') return 'fromMs=' + Math.round(ws.fromMs||0) + '&toMs=' + Math.round(ws.toMs||0);
    return 'window=all';
  }

  function esc(s){return String(s??'').replace(/[&<>"']/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;',"'":'&#39;'}[c]));}
  function fmt(n,d){return Number.isFinite(Number(n))?Number(n).toFixed(d):'0';}
  function fmtClock(ms){
    if(!ms || !Number.isFinite(Number(ms))) return '--:--:--';
    const d = new Date(Number(ms));
    return d.toTimeString().slice(0,8);
  }
  function showTip(ev,html){
    tip.innerHTML=html;
    tip.style.display='block';
    const x=Math.min(ev.clientX+14, window.innerWidth-340);
    const y=Math.min(ev.clientY+16, window.innerHeight-130);
    tip.style.left=Math.max(8,x)+'px';
    tip.style.top=Math.max(8,y)+'px';
  }
  function hideTip(){tip.style.display='none';}

  // Deterministic Brendan Gregg warm fire hash + subsystem classifier
  function hashFraction(str, seed){
    let h = seed || 2166136261;
    const s = String(str || '');
    for(let i=0; i<s.length; i++){
      h ^= s.charCodeAt(i);
      h = Math.imul(h, 16777619);
    }
    return ((h >>> 0) % 10000) / 10000;
  }

  function classifySubsystem(name){
    const l = String(name||'').toLowerCase();
    if(l === 'root') return {tag:'ROOT', color:'#f59e0b'};
    if(l.includes('pacer')||l.includes('park')||l.includes('sleep')||l.includes('waiter')) return {tag:'PACER_IDLE', color:'#94a3b8'};
    if(l.includes('isp')||l.includes('liveview')||l.includes('cmos')||l.includes('vulkan')||l.includes('bayer')||l.includes('lens')||l.includes('optical')) return {tag:'ISP_CMOS', color:'#60a5fa'};
    if(l.includes('vpu')||l.includes('mali')||l.includes('h264')||l.includes('hevc')||l.includes('codec')||l.includes('jpeg')) return {tag:'VPU', color:'#a78bfa'};
    if(l.includes('scaler')||l.includes('face')||l.includes('uniresz')||l.includes('movdc')) return {tag:'SCALER', color:'#2dd4bf'};
    if(l.includes('vglib')||l.includes('lcdc')||l.includes('render')||l.includes('display')) return {tag:'RENDER', color:'#f472b6'};
    if(l.includes('dynarmic')||l.includes('cpu.')||l.includes('armcpu')||l.includes('fastram')||l.includes('mmu')) return {tag:'CPU_JIT', color:'#34d399'};
    if(l.includes('sd')||l.includes('audio')||l.includes('dma')||l.includes('spi')) return {tag:'IO_AUDIO', color:'#fbbf24'};
    return {tag:'MMIO_HOST', color:'#fb7185'};
  }

  function flameNodeColor(d, originalColor){
    if(d && d.highlight) return '#d946ef';
    const name = (d && d.data && d.data.name) ? d.data.name : '';
    if(name === 'root') return colorMode === 'flame' ? '#ea580c' : '#cbd5e1';
    if(colorMode === 'subsystem'){
      return classifySubsystem(name).color;
    }
    // Authentic warm fire gradient (red-orange -> blaze orange -> warm amber -> gold)
    const cleanName = name.replace(/\$[0-9]+/g, '');
    const v1 = hashFraction(cleanName, 0x811c9dc5);
    const v2 = hashFraction(cleanName, 0x9e3779b9);
    const v3 = hashFraction(cleanName, 0x85ebca6b);
    const r = Math.round(208 + 46 * v1);
    const g = Math.round(74 + 148 * v2);
    const b = Math.round(22 + 44 * v3);
    return 'rgb(' + r + ',' + g + ',' + b + ')';
  }

  // Transform R.callTree into d3-flame-graph hierarchy ({name, value, _total, _self, children})
  function convertToFlameData(node){
    if(!node) return {name:'root', value:0, _total:0, _self:0, children:[]};
    const rawKids = Array.isArray(node.children) ? node.children : [];
    const kids = [];
    let kidsSum = 0;
    for(let i=0; i<rawKids.length; i++){
      const ck = convertToFlameData(rawKids[i]);
      if(ck.value > 0){
        kids.push(ck);
        kidsSum += ck.value;
      }
    }
    const selfS = Math.max(0, Number(node.selfSamples||0));
    const totS = Math.max(Number(node.totalSamples||0), kidsSum + selfS);
    return {
      name: String(node.name || 'unknown'),
      value: totS,
      _total: totS,
      _self: selfS,
      children: kids
    };
  }

  function extractHierarchyPath(d){
    const path = [];
    let cur = d;
    while(cur){
      path.unshift(String((cur.data && cur.data.name) || 'root'));
      cur = cur.parent;
    }
    return path.length ? path : ['root'];
  }

  function renderBreadcrumbs(dNode){
    const bc = document.getElementById('flameBreadcrumbs');
    const path = currentZoomPath.length ? currentZoomPath : ['root'];
    const rootTot = Math.max(1, latestFgRootTotal);
    const curVal = dNode && dNode.value != null ? Number(dNode.value) : latestFgRootTotal;
    const pctOfRoot = fmt((curVal / rootTot) * 100, 1);

    let html = '<span class="muted" style="margin-right:4px">Stack Zoom:</span>';
    path.forEach((seg, idx) => {
      const isLast = (idx === path.length - 1);
      if(idx > 0) html += '<span class="crumb-sep">&rsaquo;</span>';
      html += '<span class="crumb' + (isLast ? ' current' : '') + '" data-depth="' + idx + '" title="' + esc(seg) + '">' + esc(seg) + '</span>';
    });
    html += '<span style="flex:1"></span><span class="muted mono">' + curVal.toLocaleString() + ' samples (' + pctOfRoot + '% of window)</span>';
    bc.innerHTML = html;

    bc.querySelectorAll('.crumb:not(.current)').forEach(el => {
      el.addEventListener('click', () => {
        const targetDepth = Number(el.dataset.depth || 0);
        if(targetDepth <= 0 && fgChart){
          currentZoomPath = ['root'];
          fgChart.resetZoom();
          renderBreadcrumbs(null);
          return;
        }
        // Walk d3 selection nodes to find matching path prefix
        const targetPath = path.slice(0, targetDepth + 1).join('\u0000');
        if(window.d3 && fgChart){
          let found = null;
          window.d3.select('#flameGraph').selectAll('g').each(function(nd){
            if(!found && nd && nd.data && extractHierarchyPath(nd).join('\u0000') === targetPath){
              found = nd;
            }
          });
          if(found){
            currentZoomPath = path.slice(0, targetDepth + 1);
            fgChart.zoomTo(found);
            renderBreadcrumbs(found);
          }
        }
      });
    });
  }

  function ensureFlameGraphInstance(widthPx){
    const factory = window.flamegraph || (window.d3 && window.d3.flamegraph);
    if(!factory || !window.d3) return null;
    if(!fgChart){
      fgChart = factory()
        .width(widthPx)
        .cellHeight(20)
        .minFrameSize(1)
        .transitionDuration(240)
        .inverted(flameInverted)
        .selfValue(false)
        .tooltip(false)
        .setColorMapper(flameNodeColor)
        .onClick(function(d){
          if(d){
            currentZoomPath = extractHierarchyPath(d);
            renderBreadcrumbs(d);
          }
        });
      fgChart.setSearchMatch(function(d, term){
        if(!term) return false;
        const nm = String((d && d.data && d.data.name) || '').toLowerCase();
        return nm.includes(String(term).toLowerCase());
      });
      fgChart.setSearchHandler(function(searchResults, sum, total){
        const mb = document.getElementById('matchBadge');
        if(!searchQuery.trim()){
          mb.style.display = 'none';
          return;
        }
        const denom = Math.max(1, Number(total) || latestFgRootTotal || 1);
        mb.style.display = 'inline-block';
        mb.textContent = 'Matched: ' + fmt((Number(sum||0) / denom) * 100, 1) + '% (' + Number(sum||0).toLocaleString() + ')';
      });
    } else {
      fgChart.width(widthPx).inverted(flameInverted).setColorMapper(flameNodeColor);
    }
    return fgChart;
  }

  function bindFlameHoverTooltips(){
    if(!window.d3) return;
    const sampleMs = Math.max(1, Number(R.sampleIntervalMs || 20));
    const rootTot = Math.max(1, latestFgRootTotal);
    window.d3.select('#flameGraph').selectAll('g').on('mousemove.fujitip', function(ev, d){
      if(!d || !d.data) return;
      const nm = d.data.name || 'root';
      const tot = Number(d.data._total != null ? d.data._total : d.value || 0);
      const self = Number(d.data._self != null ? d.data._self : 0);
      const totPct = (tot / rootTot) * 100;
      const selfPct = (self / rootTot) * 100;
      const estMs = tot * sampleMs;
      const selfMs = self * sampleMs;
      const sub = classifySubsystem(nm);
      showTip(ev,
        '<div style="display:flex;align-items:center;justify-content:space-between;gap:10px;margin-bottom:4px">' +
          '<span class="mono" style="font-weight:700;color:#fff">' + esc(nm) + '</span>' +
          '<span class="badge" style="padding:1px 6px;font-size:10px;border-color:' + sub.color + ';color:' + sub.color + '">' + esc(sub.tag) + '</span>' +
        '</div>' +
        '<div>Total: <b>' + fmt(totPct, 2) + '%</b> (' + tot.toLocaleString() + ' samples &bull; ~' + fmt(estMs, 0) + ' ms)</div>' +
        '<div>Self: <b>' + fmt(selfPct, 2) + '%</b> (' + self.toLocaleString() + ' samples &bull; ~' + fmt(selfMs, 0) + ' ms)</div>'
      );
    }).on('mouseleave.fujitip', hideTip);
  }

  function renderFlame(){
    const host = document.getElementById('flameGraphHost');
    const container = document.getElementById('flameGraph');
    const fgData = convertToFlameData(rootTree);
    latestFgRootTotal = Number(fgData.value || 0);

    if(latestFgRootTotal <= 0){
      fgMounted = false;
      container.innerHTML = '<div class="empty">No Tier 2 stack samples in this time window — enable <b>Tier 2 Stacks</b> and click <b>Start Profiler</b> to render the live Flame Graph.</div>';
      document.getElementById('flameBreadcrumbs').innerHTML = '<span class="muted">Waiting for Tier 2 JVM stack samples…</span>';
      document.getElementById('matchBadge').style.display = 'none';
      return;
    }

    const hostW = Math.max(320, Math.floor((host.clientWidth || 960) - 18));
    const chart = ensureFlameGraphInstance(hostW);
    if(!chart){
      container.innerHTML = '<div class="empty">Flame graph renderer unavailable.</div>';
      return;
    }

    if(!fgMounted){
      container.innerHTML = '';
      window.d3.select('#flameGraph').datum(fgData).call(chart);
      fgMounted = true;
      currentZoomPath = ['root'];
    } else {
      chart.update(fgData);
    }

    if(searchQuery.trim()){
      chart.search(searchQuery.trim());
    } else {
      chart.clear();
      document.getElementById('matchBadge').style.display = 'none';
    }
    renderBreadcrumbs(null);
    setTimeout(bindFlameHoverTooltips, 30);
  }

  // Chart.js v4 Speed Timeline & Tier 0 Stage Chart
  function updateSpeedTimelineChart(){
    const canvas = document.getElementById('speedChart');
    if(!window.Chart || !canvas) return;
    const pts = timelineSeries;
    const labels = pts.map(p => fmtClock(p.tMs));
    const actualData = pts.map(p => Number(p.actualSpeed || 0));
    const maxData = pts.map(p => Math.min(12, Number(p.maxAchievableSpeed || 0)));
    const refData = pts.map(() => 1.0);

    if(!speedChart){
      const ctx = canvas.getContext('2d');
      const ceilGrad = ctx.createLinearGradient(0, 0, 0, 200);
      ceilGrad.addColorStop(0, 'rgba(245,158,11,0.22)');
      ceilGrad.addColorStop(1, 'rgba(245,158,11,0.01)');
      const actGrad = ctx.createLinearGradient(0, 0, 0, 200);
      actGrad.addColorStop(0, 'rgba(52,211,153,0.20)');
      actGrad.addColorStop(1, 'rgba(52,211,153,0.01)');

      speedChart = new window.Chart(ctx, {
        type: 'line',
        data: {
          labels: labels,
          datasets: [
            {
              label: 'Actual Speed (x)',
              data: actualData,
              borderColor: '#34d399',
              backgroundColor: actGrad,
              borderWidth: 2.2,
              pointRadius: 0,
              pointHoverRadius: 4,
              tension: 0.22,
              fill: true
            },
            {
              label: 'Max Achievable Ceiling (x)',
              data: maxData,
              borderColor: '#f59e0b',
              backgroundColor: ceilGrad,
              borderWidth: 1.7,
              borderDash: [5, 4],
              pointRadius: 0,
              pointHoverRadius: 4,
              tension: 0.22,
              fill: true
            },
            {
              label: '1.0x Realtime Ref',
              data: refData,
              borderColor: '#64748b',
              borderWidth: 1.2,
              borderDash: [4, 4],
              pointRadius: 0,
              pointHoverRadius: 0,
              fill: false
            }
          ]
        },
        options: {
          responsive: true,
          maintainAspectRatio: false,
          animation: false,
          interaction: { mode: 'index', intersect: false },
          onClick: function(evt, elements){
            if(!pts.length) return;
            const els = speedChart.getElementsAtEventForMode(evt, 'index', {intersect:false}, true);
            if(!els.length) return;
            const idx = els[0].index;
            const clickedPt = pts[idx];
            if(!clickedPt || !clickedPt.tMs) return;
            if(rangePickStep === 1){
              rangePickFirstMs = Number(clickedPt.fromMs || clickedPt.tMs);
              rangePickStep = 2;
              document.getElementById('timelineHint').textContent =
                'Start = ' + fmtClock(rangePickFirstMs) + ' — now click a second point on the chart for End…';
              return;
            }
            if(rangePickStep === 2){
              const secondMs = Number(clickedPt.tMs);
              const lo = Math.min(rangePickFirstMs, secondMs);
              const hi = Math.max(rangePickFirstMs + 500, secondMs);
              rangePickStep = 0;
              rangePickFirstMs = null;
              document.getElementById('btnPickRangeChart').classList.remove('active');
              document.getElementById('timelineHint').textContent =
                'Hover for exact telemetry • Shift+Click chart to set T0 → Latest';
              setWindowState({mode:'RANGE', fromMs: lo, toMs: hi});
              return;
            }
            if(evt && evt.native && evt.native.shiftKey){
              setWindowState({mode:'SINCE_EPOCH', sinceMs: Number(clickedPt.fromMs || clickedPt.tMs)});
            }
          },
          plugins: {
            legend: {
              position: 'top',
              align: 'end',
              labels: { color: '#cfc9c2', boxWidth: 12, boxHeight: 3, font: { size: 11.5 } }
            },
            tooltip: {
              backgroundColor: '#09090b',
              borderColor: '#52525b',
              borderWidth: 1,
              titleColor: '#f4f4f5',
              bodyColor: '#e4e4e7',
              callbacks: {
                afterBody: function(items){
                  if(!items.length) return '';
                  const p = pts[items[0].dataIndex];
                  if(!p) return '';
                  return 'Target: ' + (p.uncapped ? 'UNCAPPED (Max)' : fmt(p.targetSpeed, 2) + 'x');
                }
              }
            }
          },
          scales: {
            x: {
              ticks: { color: '#8b8680', maxTicksLimit: 9, font: { size: 10.5 } },
              grid: { color: 'rgba(63,63,70,0.28)' }
            },
            y: {
              beginAtZero: true,
              suggestedMax: 1.6,
              ticks: {
                color: '#8b8680',
                font: { size: 10.5 },
                callback: function(v){ return Number(v).toFixed(1) + 'x'; }
              },
              grid: { color: 'rgba(63,63,70,0.32)' }
            }
          }
        }
      });
    } else {
      speedChart.data.labels = labels;
      speedChart.data.datasets[0].data = actualData;
      speedChart.data.datasets[1].data = maxData;
      speedChart.data.datasets[2].data = refData;
      speedChart.update('none');
    }
  }

  function updateStageChart(stages){
    const canvas = document.getElementById('stageChart');
    if(!window.Chart || !canvas) return;
    const labels = stages.map(s => String(s.id || ''));
    const dataPct = stages.map(s => Number(s.pct || 0));
    const bgColors = stages.map(s => STAGE_COLORS[s.id] || '#60a5fa');

    if(!stageChart){
      stageChart = new window.Chart(canvas.getContext('2d'), {
        type: 'bar',
        data: {
          labels: labels,
          datasets: [{
            label: 'Wall Share (%)',
            data: dataPct,
            backgroundColor: bgColors,
            borderRadius: 4,
            barThickness: 15
          }]
        },
        options: {
          indexAxis: 'y',
          responsive: true,
          maintainAspectRatio: false,
          animation: false,
          plugins: {
            legend: { display: false },
            tooltip: {
              backgroundColor: '#09090b',
              borderColor: '#52525b',
              borderWidth: 1,
              callbacks: {
                label: function(ctx){
                  const st = stages[ctx.dataIndex] || {};
                  return fmt(st.pct||0, 1) + '% (' + fmt(st.msPerSec||0, 1) + ' ms/s • ' + fmt(st.callsPerSec||0, 1) + ' Hz)';
                }
              }
            }
          },
          scales: {
            x: {
              beginAtZero: true,
              max: 100,
              ticks: { color: '#8b8680', font: { size: 10.5 }, callback: function(v){ return v + '%'; } },
              grid: { color: 'rgba(63,63,70,0.28)' }
            },
            y: {
              ticks: { color: '#dcd7d0', font: { family: 'ui-monospace,monospace', size: 11 } },
              grid: { display: false }
            }
          }
        }
      });
    } else {
      stageChart.data.labels = labels;
      stageChart.data.datasets[0].data = dataPct;
      stageChart.data.datasets[0].backgroundColor = bgColors;
      stageChart.update('none');
    }
  }

  function renderMmio(){
    const q = (document.getElementById('mmioSearch').value||'').trim().toLowerCase();
    const filtered = mmioRows.filter(r => !q || String(r.pageBaseHex||'').toLowerCase().includes(q) || String(r.device||'').toLowerCase().includes(q));
    filtered.sort((a,b)=>{
      const av=a[mmioSort.k], bv=b[mmioSort.k];
      if(typeof av==='string'||typeof bv==='string') return mmioSort.dir*String(av||'').localeCompare(String(bv||''));
      return mmioSort.dir*((Number(av)||0)-(Number(bv)||0));
    });
    const tb = document.querySelector('#mmioTable tbody');
    if(!filtered.length){ tb.innerHTML='<tr><td colspan="7" class="empty">No MMIO page samples in this window.</td></tr>'; return; }
    tb.innerHTML = filtered.map(r =>
      '<tr><td class="mono">'+esc(r.pageBaseHex)+'</td><td>'+esc(r.device)+'</td>'+
      '<td class="num">'+Number(r.totalHits||0).toLocaleString()+'</td>'+
      '<td class="num">'+Number(r.reads||0).toLocaleString()+'</td>'+
      '<td class="num">'+Number(r.writes||0).toLocaleString()+'</td>'+
      '<td class="num">'+fmt((r.totalMicros||0)/1000,2)+'</td>'+
      '<td class="num">'+fmt(r.avgNanos||0,0)+'</td></tr>'
    ).join('');
  }

  function matchScore(node, q){
    if(!q) return 0;
    const hit = String(node.name||'').toLowerCase().includes(q);
    if(hit) return Number(node.totalSamples||0);
    let sum = 0;
    (node.children||[]).forEach(c=>{ sum += matchScore(c, q); });
    return sum;
  }

  function renderTree(){
    const el = document.getElementById('callTree');
    const rootTotal = Number(rootTree.totalSamples||0);
    if(rootTotal <= 0){
      el.innerHTML = '<div class="empty">No Tier 2 call tree data in this window.</div>';
      return;
    }
    const q = searchQuery.trim().toLowerCase();
    const out = [];
    function walk(node, pathKey, depth){
      const kids = (node.children||[]).slice().sort((a,b)=>(b.totalSamples||0)-(a.totalSamples||0));
      const hasKids = kids.length > 0;
      const isOpen = expanded.has(pathKey) || (q && matchScore(node, q) > 0 && depth < 12);
      const totPct = (Number(node.totalSamples||0)/rootTotal)*100;
      const selfPct = (Number(node.selfSamples||0)/rootTotal)*100;
      const hit = q && String(node.name||'').toLowerCase().includes(q);
      const col = classifySubsystem(node.name).color;
      out.push('<div class="tree-row'+(hit?' match':'')+'" style="padding-left:'+(depth*16+6)+'px" data-p="'+esc(pathKey)+'">'+
        '<span class="twisty">'+(hasKids?(isOpen?'▾':'▸'):'·')+'</span>'+
        '<span class="pill-dot" style="background:'+col+'"></span>'+
        '<span class="tree-name mono" title="'+esc(node.name)+'">'+esc(node.name)+'</span>'+
        '<span class="tree-bar"><div class="bar-fill" style="width:'+Math.min(100,totPct).toFixed(1)+'%;background:'+col+'"></div></span>'+
        '<span class="tree-pct">'+fmt(totPct,1)+'% <span class="muted">(self '+fmt(selfPct,1)+'%)</span></span>'+
      '</div>');
      if(hasKids && isOpen){
        kids.forEach(c=>walk(c, pathKey + '>' + String(c.name||''), depth+1));
      }
    }
    walk(rootTree, 'root', 0);
    el.innerHTML = out.join('');
    el.querySelectorAll('.tree-row').forEach(row=>row.addEventListener('click',()=>{
      const p = row.dataset.p;
      if(expanded.has(p)) expanded.delete(p); else expanded.add(p);
      renderTree();
    }));
  }

  function syncWindowToolbarUi(){
    const chip = document.getElementById('activeWindowChip');
    const clearBtn = document.getElementById('btnClearWindow');
    document.querySelectorAll('.win-preset').forEach(btn => {
      const w = btn.dataset.w;
      const match = (windowState.mode === 'ALL' && w === 'all') ||
        (windowState.mode === 'LAST_SECONDS' && Number(w) === Number(windowState.windowSec));
      btn.classList.toggle('active', match);
    });
    if(windowState.mode === 'ALL'){
      chip.textContent = 'Window: All Session (' + fmt(R.wallSeconds||0, 1) + 's)';
      clearBtn.style.display = 'none';
    } else if(windowState.mode === 'LAST_SECONDS'){
      chip.textContent = 'Rolling Last ' + windowState.windowSec + 's (' + fmt(R.wallSeconds||0, 1) + 's)';
      clearBtn.style.display = 'inline-block';
    } else if(windowState.mode === 'SINCE_EPOCH'){
      chip.textContent = 'Since ' + fmtClock(windowState.sinceMs) + ' → Live (' + fmt(R.wallSeconds||0, 1) + 's)';
      clearBtn.style.display = 'inline-block';
    } else if(windowState.mode === 'RANGE'){
      chip.textContent = fmtClock(windowState.fromMs) + ' .. ' + fmtClock(windowState.toMs) + ' (' + fmt(R.wallSeconds||0, 1) + 's)';
      clearBtn.style.display = 'inline-block';
    }
  }

  function applyReport(nextReport, tsLabel){
    R = nextReport || {};
    if(tsLabel) generatedAtLabel = tsLabel;
    const S = R.speedStats || {};
    const SL = R.sliceMetrics || {};
    const MM = R.mmioMetrics || {};
    const SD = R.sliceDiagnostics || {};
    const JC = R.jitCacheMetrics || {};
    const W = R.window || {};

    const fullBuckets = Array.isArray(W.timelineBuckets) ? W.timelineBuckets : [];
    const speedHist = Array.isArray(S.history) ? S.history : [];
    timelineSeries = (windowState.mode === 'RANGE' && speedHist.length >= 2)
      ? speedHist
      : (fullBuckets.length >= 2 ? fullBuckets : speedHist);

    mmioRows = Array.isArray(R.topMmioPages) ? R.topMmioPages.slice() : [];
    rootTree = R.callTree || {name:'root', totalSamples:0, selfSamples:0, children:[]};

    const ispBackend = R.ispBackend || (S.pipelineBreakdown && S.pipelineBreakdown.ispBackend) || 'NONE';
    document.getElementById('metaLine').textContent =
      'Updated ' + (generatedAtLabel||'') + ' • Window ' + fmt(R.wallSeconds,2) + 's • Samples ' + Number(R.totalSamples||0).toLocaleString() +
      ' (interval ' + (R.sampleIntervalMs||20) + 'ms) • SMP-MT ' + (R.smpHostThreads?'ON':'OFF');
    const badges = [];
    const st = S.realtimeStatus || 'REALTIME_LOCKED';
    const stCls = st==='REALTIME_LOCKED'?'green':(st==='THROTTLED_BELOW_TARGET'?'amber':'sky');
    badges.push('<span class="badge '+stCls+'">'+esc(st)+'</span>');
    badges.push('<span class="badge '+(ispBackend==='VULKAN_GPU'?'green':'sky')+'">ISP: '+esc(ispBackend)+'</span>');
    badges.push('<span class="badge '+(R.active?'amber':'')+'">Tier 1: '+(R.active?'ACTIVE':'STOPPED')+'</span>');
    badges.push('<span class="badge">Tier 2 Stacks: '+(R.sampleStacks===false?'OFF (0 safepoints)':'ON')+'</span>');
    document.getElementById('headerBadges').innerHTML = badges.join('');

    const hasCum = (!R.window || R.window.mode === 'all') && Number(R.wallSeconds||0) > 0.001 && Number(R.virtualTicksDelta||0) > 0;
    const actual = hasCum ? Number(R.realTimeRatio||0) : Number(S.actualSpeed||R.realTimeRatio||0);
    const maxSpd = hasCum && R.cumulativeMaxAchievableSpeed!=null ? Number(R.cumulativeMaxAchievableSpeed) : Number(S.maxAchievableSpeed||actual);
    const headroom = hasCum && R.cumulativeHeadroomPercent!=null ? Number(R.cumulativeHeadroomPercent) : Number(S.headroomPercent||0);
    const mips = hasCum ? Number(R.effectiveVirtualMips||R.avgMips||0) : Number(S.effectiveMips||R.avgMips||0);
    const tgt = S.uncapped ? 'UNCAPPED (Max)' : fmt(S.targetSpeed||1,2)+'x';
    const kpis = [
      {lbl:'Actual Speed', val:fmt(actual,2)+'x', hint:fmt(actual*100,0)+'% • Target '+tgt},
      {lbl:'Max Achievable Speed', val:fmt(maxSpd,2)+'x', hint:headroom>=2?('Headroom '+fmt(headroom,1)+'%'):'CPU / Host Bound', cls:'ceiling'},
      {lbl:'Effective MIPS', val:fmt(mips,1), hint:fmt((S.virtualTicksPerSec||0)/1e6,2)+'M vticks/s'},
      {lbl:'Avg Slice Length', val:fmt(SL.avgNativeSliceInstructions||0,0)+' insns', hint:(SL.sliceCount||0).toLocaleString()+' slices • WFI '+fmt(SL.wfiRatioPct||0,1)+'%'},
      {lbl:'MMIO Upcall Rate', val:fmt((MM.callsPerSec||0)/1000,1)+'k / s', hint:(MM.totalCalls||0).toLocaleString()+' calls (R '+((MM.reads||0).toLocaleString())+' / W '+((MM.writes||0).toLocaleString())+')'},
      {lbl:'Pacer Resyncs', val:String(S.resyncCount||0), hint:'Frames +'+String(R.publishedFramesDelta||0)}
    ];
    document.getElementById('kpiCards').innerHTML = kpis.map(k =>
      '<div class="kpi '+(k.cls||'')+'"><div class="lbl">'+esc(k.lbl)+'</div><div class="val">'+esc(k.val)+'</div><div class="hint">'+esc(k.hint)+'</div></div>'
    ).join('');

    const pb = R.pipelineBreakdown || S.pipelineBreakdown || {};
    const stages = Array.isArray(pb.stages) ? pb.stages : [];
    document.getElementById('stageMeta').textContent = 'Source: ' + (pb.source||'tier0_probes') + ' • ISP Backend: ' + ispBackend;
    const stBody = document.querySelector('#stageTable tbody');
    if(!stages.length){
      stBody.innerHTML = '<tr><td colspan="8" class="empty">No Tier 0 stage samples recorded yet.</td></tr>';
    } else {
      stBody.innerHTML = stages.map(s=>{
        const col = STAGE_COLORS[s.id] || '#60a5fa';
        const pct = Math.max(0, Math.min(100, Number(s.pct||0)));
        return '<tr><td><span class="pill-dot" style="background:'+col+'"></span><b>'+esc(s.id)+'</b></td>'+
          '<td class="bar-cell"><div class="bar-bg"><div class="bar-fill" style="width:'+pct.toFixed(1)+'%;background:'+col+'"></div></div></td>'+
          '<td class="num">'+fmt(pct,1)+'%</td>'+
          '<td class="num">'+fmt(s.msPerSec||0,1)+'</td>'+
          '<td class="num">'+fmt(s.callsPerSec||0,1)+'</td>'+
          '<td class="num">'+fmt(s.avgMicros||0,1)+'</td>'+
          '<td class="num">'+fmt(s.maxMicros||0,1)+'</td>'+
          '<td class="num">'+Number(s.calls||0).toLocaleString()+'</td></tr>';
      }).join('');
    }
    updateStageChart(stages);

    document.getElementById('sliceMeta').textContent =
      'Avg budget ' + fmt(SD.avgBudget||0,0) + ' • Shortened ' + Number(SD.deadlineShortenedCount||0).toLocaleString();
    const exits = Array.isArray(SD.exitReasons) ? SD.exitReasons : [];
    const exBody = document.querySelector('#exitTable tbody');
    exBody.innerHTML = exits.length ? exits.map(e=>
      '<tr><td class="mono">'+esc(e.reason)+'</td><td class="bar-cell"><div class="bar-bg"><div class="bar-fill" style="width:'+Math.min(100,Number(e.pct||0))+'%;background:var(--sky)"></div></div></td>'+
      '<td class="num">'+Number(e.count||0).toLocaleString()+'</td><td class="num">'+fmt(e.pct,1)+'%</td></tr>'
    ).join('') : '<tr><td colspan="4" class="empty">No Tier 1 slice-exit data recorded.</td></tr>';

    const caps = Array.isArray(SD.topCapDevices) ? SD.topCapDevices : [];
    const capBody = document.querySelector('#capTable tbody');
    capBody.innerHTML = caps.length ? caps.map(c=>
      '<tr><td class="mono">'+esc(c.device)+'</td><td class="bar-cell"><div class="bar-bg"><div class="bar-fill" style="width:'+Math.min(100,Number(c.pct||0))+'%;background:var(--amber)"></div></div></td>'+
      '<td class="num">'+Number(c.count||0).toLocaleString()+'</td><td class="num">'+fmt(c.pct,1)+'%</td></tr>'
    ).join('') : '<tr><td colspan="4" class="empty">No slice-capping device hotspots (&lt;8192 insns).</td></tr>';

    const jitSupported = !!JC.supported;
    const jitClears = Number(JC.clearTotal||0);
    const jitRange = Number(JC.invalidateRangeTotal||0);
    const fmInvalAll = Number(JC.fastmemInvalidateAllTotal||0);
    const fmMprot = Number(JC.fastmemMprotectCalls||0);
    const fmMs = Number(JC.fastmemInvalidateMs||0);
    const ptDirty = Number(JC.ptWriteCodeDirtyTotal||0);
    const jitCard = document.getElementById('jitCacheCard');
    const jitBadge = document.getElementById('jitHealthBadge');
    const jitStorm = jitClears >= 4 || fmMs >= 10.0;
    const jitWarn = !jitStorm && (jitClears > 0 || fmInvalAll > 0 || ptDirty > 0);
    jitCard.classList.toggle('danger-border', jitStorm);
    jitCard.classList.toggle('warn-border', jitWarn);
    if(!jitSupported && jitClears === 0 && jitRange === 0 && fmMprot === 0){
      jitBadge.className = 'badge';
      jitBadge.textContent = 'Native Counter Unavailable';
    } else if(jitStorm){
      jitBadge.className = 'badge red';
      jitBadge.textContent = 'CLEAR STORM (' + jitClears.toLocaleString() + ' clears)';
    } else if(jitWarn){
      jitBadge.className = 'badge amber';
      jitBadge.textContent = 'Active Invalidations (' + jitClears.toLocaleString() + ')';
    } else {
      jitBadge.className = 'badge green';
      jitBadge.textContent = '0 Full Clears (Hot JIT)';
    }
    document.getElementById('jitMeta').textContent =
      'Window: ' + (W.label || 'All Session') + ' • Fastmem resync ' + fmt(fmMs, 2) + ' ms';
    const jitKpiList = [
      {lbl:'Full ClearCache', val:jitClears.toLocaleString(), hint:'4×64 MiB JIT wipes', cls:jitStorm?'danger':(jitClears>0?'ceiling':'')},
      {lbl:'Range Invalidations', val:jitRange.toLocaleString(), hint:'Local InvalidateCacheRange'},
      {lbl:'Fastmem Invalidate All', val:fmInvalAll.toLocaleString(), hint:'Resync wall ' + fmt(fmMs, 2) + ' ms', cls:fmMs>=10?'danger':(fmInvalAll>0?'ceiling':'')},
      {lbl:'Fastmem mprotect()', val:fmMprot.toLocaleString(), hint:'OS page-prot updates', cls:fmMprot>=500?'danger':(fmMprot>=50?'ceiling':'')},
      {lbl:'PT Writes -> Code Dirty', val:ptDirty.toLocaleString(), hint:'L1/L2 overlapping code', cls:ptDirty>0?'ceiling':''}
    ];
    document.getElementById('jitKpis').innerHTML = jitKpiList.map(k =>
      '<div class="kpi '+(k.cls||'')+'"><div class="lbl">'+esc(k.lbl)+'</div><div class="val">'+esc(k.val)+'</div><div class="hint">'+esc(k.hint)+'</div></div>'
    ).join('');
    const cbr = JC.clearByReason || {};
    const jitReasons = [
      {id:'iciallu', label:'ICIALLU / SMC (code write)', count:Number(cbr.iciallu||0), col:'var(--amber)'},
      {id:'ptDirty', label:'PT Dirty (L1/L2 code remap)', count:Number(cbr.ptDirty||0), col:'var(--red)'},
      {id:'sctlrTlb', label:'SCTLR.M / TTBR / ASID / TLB', count:Number(cbr.sctlrTlb||0), col:'var(--violet)'},
      {id:'hostApi', label:'Host API (clear / unmap / reset)', count:Number(cbr.hostApi||0), col:'var(--sky)'},
      {id:'xcoreApply', label:'Cross-Core Broadcast Apply', count:Number(cbr.xcoreApply||0), col:'var(--pink)'}
    ].filter(r => r.count > 0);
    const jrBody = document.querySelector('#jitReasonTable tbody');
    jrBody.innerHTML = jitReasons.length ? jitReasons.map(r => {
      const p = jitClears > 0 ? (r.count * 100 / jitClears) : 0;
      return '<tr><td class="mono">'+esc(r.label)+'</td><td class="bar-cell"><div class="bar-bg"><div class="bar-fill" style="width:'+Math.min(100,p).toFixed(1)+'%;background:'+r.col+'"></div></div></td>'+
        '<td class="num">'+r.count.toLocaleString()+'</td><td class="num">'+fmt(p,1)+'%</td></tr>';
    }).join('') : '<tr><td colspan="4" class="empty">Zero full ClearCache() events in selected window.</td></tr>';

    if(isHttpLive){
      document.getElementById('btnProfStart').disabled = !!R.active;
      document.getElementById('btnProfStop').disabled = !R.active;
    }

    syncWindowToolbarUi();
    updateSpeedTimelineChart();
    renderMmio();
    renderFlame();
    renderTree();
  }

  // Interactive Table, Flame Graph & View Mode Listeners
  document.querySelectorAll('#mmioTable th.sort').forEach(th=>th.addEventListener('click',()=>{
    const k=th.dataset.k;
    if(mmioSort.k===k) mmioSort.dir=-mmioSort.dir; else mmioSort={k,dir:-1};
    renderMmio();
  }));
  document.getElementById('mmioSearch').addEventListener('input', renderMmio);
  document.getElementById('stackSearch').addEventListener('input', e=>{
    searchQuery = e.target.value || '';
    if(fgChart && fgMounted){
      if(searchQuery.trim()) fgChart.search(searchQuery.trim());
      else { fgChart.clear(); document.getElementById('matchBadge').style.display='none'; }
    }
    renderTree();
  });
  document.getElementById('btnResetZoom').addEventListener('click', ()=>{
    currentZoomPath = ['root'];
    if(fgChart && fgMounted) fgChart.resetZoom();
    renderBreadcrumbs(null);
  });
  document.getElementById('btnOrientFlame').addEventListener('click', ()=>{
    flameInverted = false;
    document.getElementById('btnOrientFlame').classList.add('fire-active');
    document.getElementById('btnOrientIcicle').classList.remove('fire-active');
    fgMounted = false;
    renderFlame();
  });
  document.getElementById('btnOrientIcicle').addEventListener('click', ()=>{
    flameInverted = true;
    document.getElementById('btnOrientIcicle').classList.add('fire-active');
    document.getElementById('btnOrientFlame').classList.remove('fire-active');
    fgMounted = false;
    renderFlame();
  });
  document.getElementById('btnPaletteFire').addEventListener('click', ()=>{
    colorMode = 'flame';
    document.getElementById('btnPaletteFire').classList.add('fire-active');
    document.getElementById('btnPaletteSubsys').classList.remove('fire-active');
    renderFlame();
  });
  document.getElementById('btnPaletteSubsys').addEventListener('click', ()=>{
    colorMode = 'subsystem';
    document.getElementById('btnPaletteSubsys').classList.add('fire-active');
    document.getElementById('btnPaletteFire').classList.remove('fire-active');
    renderFlame();
  });

  function setMode(m){
    document.getElementById('flameSection').style.display = (m==='tree')?'none':'block';
    document.getElementById('treeSection').style.display = (m==='flame')?'none':'block';
    ['btnBoth','btnFlame','btnTree'].forEach(id=>document.getElementById(id).classList.remove('active'));
    document.getElementById(m==='both'?'btnBoth':(m==='flame'?'btnFlame':'btnTree')).classList.add('active');
    if(m !== 'tree') renderFlame();
  }
  document.getElementById('btnBoth').addEventListener('click',()=>setMode('both'));
  document.getElementById('btnFlame').addEventListener('click',()=>setMode('flame'));
  document.getElementById('btnTree').addEventListener('click',()=>setMode('tree'));

  if(window.ResizeObserver){
    let resizeRaf = 0;
    const ro = new ResizeObserver(() => {
      if(!fgMounted || !fgChart) return;
      cancelAnimationFrame(resizeRaf);
      resizeRaf = requestAnimationFrame(() => {
        const host = document.getElementById('flameGraphHost');
        const nextW = Math.max(320, Math.floor((host.clientWidth || 960) - 18));
        fgChart.width(nextW);
        renderFlame();
      });
    });
    ro.observe(document.getElementById('flameGraphHost'));
  }

  // Live Auto-Refresh, Remote Controls & Time-Window Switching
  const proto = window.location.protocol;
  const isHttpLive = (proto === 'http:' || proto === 'https:');
  const chkAuto = document.getElementById('chkAutoRefresh');
  const selInt = document.getElementById('selRefreshInterval');
  const btnPause = document.getElementById('btnPauseLive');
  const btnRefreshNow = document.getElementById('btnRefreshNow');
  const chkStacks = document.getElementById('chkSampleStacks');
  const btnStart = document.getElementById('btnProfStart');
  const btnStop = document.getElementById('btnProfStop');
  const btnReset = document.getElementById('btnProfReset');
  const liveBadge = document.getElementById('liveModeBadge');
  const liveDot = document.getElementById('liveDot');
  const liveText = document.getElementById('liveModeText');
  const liveStatus = document.getElementById('livePollStatus');

  let livePaused = (windowState.mode === 'RANGE');
  let pollTimer = null;
  let pollInFlight = false;
  let pollCount = 0;
  let lastPollErr = false;

  function setWindowState(nextWs){
    windowState = nextWs || {mode:'ALL'};
    if(windowState.mode === 'RANGE'){
      livePaused = true;
    } else if(livePaused && chkAuto.checked){
      livePaused = false;
    }
    syncWindowToolbarUi();
    rescheduleTimer();
    if(isHttpLive){
      pollReportOnce();
    }
  }

  document.querySelectorAll('.win-preset').forEach(btn => {
    btn.addEventListener('click', () => {
      const raw = btn.dataset.w;
      if(raw === 'all') setWindowState({mode:'ALL'});
      else setWindowState({mode:'LAST_SECONDS', windowSec: Number(raw)});
    });
  });
  document.getElementById('btnApplyCustomWin').addEventListener('click', () => {
    const val = Math.max(1, Math.min(300, Math.round(Number(document.getElementById('inpCustomWinSec').value)||15)));
    document.getElementById('inpCustomWinSec').value = String(val);
    setWindowState({mode:'LAST_SECONDS', windowSec: val});
  });
  document.getElementById('btnMarkSinceNow').addEventListener('click', () => {
    const serverNow = (R.window && R.window.serverNowMs) ? Number(R.window.serverNowMs) : Date.now();
    setWindowState({mode:'SINCE_EPOCH', sinceMs: serverNow});
  });
  document.getElementById('btnClearWindow').addEventListener('click', () => {
    setWindowState({mode:'ALL'});
  });
  document.getElementById('btnPickRangeChart').addEventListener('click', () => {
    if(rangePickStep === 0){
      rangePickStep = 1;
      rangePickFirstMs = null;
      document.getElementById('btnPickRangeChart').classList.add('active');
      document.getElementById('timelineHint').textContent =
        'Step 1/2: Click a start point on the Speed Timeline chart…';
    } else {
      rangePickStep = 0;
      rangePickFirstMs = null;
      document.getElementById('btnPickRangeChart').classList.remove('active');
      document.getElementById('timelineHint').textContent =
        'Hover for exact telemetry • Shift+Click chart to set T0 → Latest';
    }
  });

  function updateLiveChrome(){
    if(!isHttpLive){
      liveBadge.className = 'badge';
      liveDot.className = 'live-dot';
      liveText.textContent = 'Offline Snapshot';
      liveStatus.textContent = 'Saved HTML file — live polling disabled';
      [chkAuto, selInt, btnPause, btnRefreshNow, chkStacks, btnStart, btnStop, btnReset].forEach(el=>{ el.disabled = true; });
      document.querySelectorAll('.win-preset,#inpCustomWinSec,#btnApplyCustomWin,#btnMarkSinceNow,#btnPickRangeChart').forEach(el=>{ el.disabled = true; });
      document.getElementById('lblAutoRefresh').classList.add('disabled');
      document.getElementById('lblSampleStacks').classList.add('disabled');
      return;
    }
    const activeAuto = chkAuto.checked && !livePaused;
    if(lastPollErr){
      liveBadge.className = 'badge amber';
      liveDot.className = 'live-dot warn';
      liveText.textContent = 'RECONNECTING…';
    } else if(windowState.mode === 'RANGE'){
      liveBadge.className = 'badge sky';
      liveDot.className = 'live-dot';
      liveText.textContent = 'FROZEN RANGE';
    } else if(activeAuto){
      liveBadge.className = 'badge green';
      liveDot.className = 'live-dot on';
      liveText.textContent = 'LIVE AUTO-REFRESH';
    } else {
      liveBadge.className = 'badge sky';
      liveDot.className = 'live-dot';
      liveText.textContent = livePaused ? 'LIVE PAUSED' : 'MANUAL MODE';
    }
    btnPause.textContent = livePaused ? 'Resume' : 'Pause';
  }

  async function pollReportOnce(){
    if(!isHttpLive || pollInFlight) return;
    pollInFlight = true;
    try{
      const qs = buildWindowQueryString(windowState);
      const resp = await fetch('/api/profiler/report?' + qs, {cache:'no-store', headers:{'Accept':'application/json'}});
      if(!resp.ok) throw new Error('HTTP '+resp.status);
      const next = await resp.json();
      pollCount++;
      lastPollErr = false;
      const nowStr = new Date().toLocaleTimeString();
      liveStatus.textContent = 'Last sync ' + nowStr + ' (#' + pollCount + ')';
      applyReport(next, new Date().toISOString());
    }catch(err){
      lastPollErr = true;
      liveStatus.textContent = 'Sync failed (' + (err && err.message ? err.message : 'offline') + ')';
    }finally{
      pollInFlight = false;
      updateLiveChrome();
    }
  }

  function rescheduleTimer(){
    if(pollTimer){ clearInterval(pollTimer); pollTimer = null; }
    updateLiveChrome();
    if(isHttpLive && chkAuto.checked && !livePaused && windowState.mode !== 'RANGE'){
      const ms = Math.max(500, Number(selInt.value)||2000);
      pollTimer = setInterval(()=>{ if(!document.hidden) pollReportOnce(); }, ms);
    }
  }

  async function sendControlPost(url, bodyObj){
    if(!isHttpLive) return;
    try{
      const opts = {method:'POST', headers:{'Accept':'application/json'}};
      if(bodyObj !== undefined){
        opts.headers['Content-Type'] = 'application/json';
        opts.body = JSON.stringify(bodyObj);
      }
      const resp = await fetch(url, opts);
      if(!resp.ok) throw new Error('HTTP '+resp.status);
      const data = await resp.json();
      if(windowState.mode === 'ALL' && data && typeof data === 'object' && ('speedStats' in data || 'sliceMetrics' in data)){
        applyReport(data, new Date().toISOString());
      } else {
        await pollReportOnce();
      }
    }catch(err){
      liveStatus.textContent = 'Command failed: ' + (err && err.message ? err.message : 'error');
    }
  }

  if(isHttpLive){
    chkAuto.checked = true;
    chkStacks.checked = (R.sampleStacks !== false);
    chkAuto.addEventListener('change', rescheduleTimer);
    selInt.addEventListener('change', rescheduleTimer);
    btnPause.addEventListener('click', ()=>{
      livePaused = !livePaused;
      rescheduleTimer();
      if(!livePaused && chkAuto.checked) pollReportOnce();
    });
    btnRefreshNow.addEventListener('click', ()=>pollReportOnce());
    btnStart.addEventListener('click', ()=>{
      const iv = Math.max(5, Number(R.sampleIntervalMs)||20);
      sendControlPost('/api/profiler/start', {intervalMs: iv, sampleStacks: !!chkStacks.checked});
    });
    btnStop.addEventListener('click', ()=>sendControlPost('/api/profiler/stop'));
    btnReset.addEventListener('click', ()=>{
      currentZoomPath = ['root'];
      fgMounted = false;
      windowState = {mode:'ALL'};
      sendControlPost('/api/profiler/reset', {});
    });
    document.addEventListener('visibilitychange', ()=>{ if(!document.hidden && chkAuto.checked && !livePaused) pollReportOnce(); });
  }

  applyReport(R, generatedAtLabel);
  rescheduleTimer();
})();
</script>
</body>
</html>
""".trimIndent()
}
