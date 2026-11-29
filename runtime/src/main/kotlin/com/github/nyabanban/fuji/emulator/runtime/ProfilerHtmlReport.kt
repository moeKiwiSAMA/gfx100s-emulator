package com.github.nyabanban.fuji.emulator.runtime

import java.time.Instant

/**
 * Generates a 100% self-contained single-file HTML/CSS/JS interactive performance report
 * with zero external CDN or network dependencies.
 *
 * Supports two automatic runtime modes:
 * 1. **Live HTTP Mode** (`window.location.protocol === 'http:' || 'https:'` when opened via
 *    `GET /api/profiler/report.html`): enables live auto-refresh polling (`GET /api/profiler/report`
 *    at `1s / 2s / 5s`), Pause/Resume, and live remote Start / Stop / Reset Profiler controls while
 *    preserving filter text, sort column, Call Tree expansion, and Flame Graph zoom path in-place.
 * 2. **Offline Snapshot Mode** (`file:` when opened from an exported `fuji-profiler-<ts>.html` file):
 *    displays an `Offline Snapshot` badge and disables polling/remote buttons with zero network calls.
 */
object ProfilerHtmlReport {
    fun render(report: Map<String, Any?>, generatedAt: Instant = Instant.now()): String {
        val payload = linkedMapOf<String, Any?>(
            "generatedAtUtc" to generatedAt.toString(),
            "report" to report,
        )
        val rawJson = Formats.json.writeValueAsString(payload)
        val safeJson = escapeForInlineScript(rawJson)
        return HTML_TEMPLATE.replace("__FUJI_PROFILER_JSON__", safeJson)
    }

    internal fun escapeForInlineScript(json: String): String =
        json.replace("</", "<\\/")
            .replace("<!--", "<\\!--")
            .replace("\u2028", "\\u2028")
            .replace("\u2029", "\\u2029")

    private val HTML_TEMPLATE: String = """
<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>GFX100S Emulator — Interactive Pipeline Profiler Report</title>
<style>
:root{
  --bg:#111010;--panel:#181717;--panel2:#201f1f;--border:#2f2d2d;--text:#eae7e4;--muted:#9f9a94;
  --green:#6fd38a;--sky:#7ab8eb;--amber:#f59e0b;--red:#ef4444;--violet:#b794f4;--teal:#4fd1c5;--pink:#f472b6;--gray:#6b7280;
}
*{box-sizing:border-box}
body{margin:0;padding:18px 22px 44px;background:var(--bg);color:var(--text);font-family:ui-sans-serif,-apple-system,BlinkMacSystemFont,"Segoe UI",Roboto,Helvetica,Arial,sans-serif;font-size:13px;line-height:1.45}
code,.mono{font-family:ui-monospace,SFMono-Regular,Menlo,Consolas,monospace}
.wrap{max-width:1360px;margin:0 auto}
header{display:flex;flex-wrap:wrap;align-items:center;justify-content:space-between;gap:12px;padding-bottom:14px;border-bottom:1px solid var(--border);margin-bottom:12px}
h1{margin:0;font-size:19px;font-weight:650;letter-spacing:.2px}
.sub{color:var(--muted);font-size:12px;margin-top:2px}
.badges{display:flex;flex-wrap:wrap;gap:8px;align-items:center}
.badge{padding:3px 9px;border-radius:999px;font-size:11px;font-weight:600;border:1px solid var(--border);background:var(--panel2);color:var(--text)}
.badge.green{border-color:#265b37;background:#132a1b;color:var(--green)}
.badge.sky{border-color:#254d70;background:#122335;color:var(--sky)}
.badge.amber{border-color:#6b460a;background:#2b1e08;color:var(--amber)}
.badge.red{border-color:#6f1d1d;background:#2b1212;color:var(--red)}
.live-bar{display:flex;flex-wrap:wrap;align-items:center;justify-content:space-between;gap:10px;background:var(--panel);border:1px solid var(--border);border-radius:10px;padding:9px 14px;margin-bottom:16px}
.live-grp{display:flex;flex-wrap:wrap;align-items:center;gap:8px}
.live-sep{width:1px;height:18px;background:var(--border);margin:0 2px}
.live-dot{display:inline-block;width:8px;height:8px;border-radius:50%;margin-right:6px;background:var(--gray)}
.live-dot.on{background:var(--green);box-shadow:0 0 8px rgba(111,211,138,.7)}
.live-dot.warn{background:var(--amber)}
label.chk{display:inline-flex;align-items:center;gap:5px;font-size:12px;color:var(--text);cursor:pointer;user-select:none}
label.chk input{accent-color:var(--sky);cursor:pointer}
select.sel{background:#0e0d0d;color:var(--text);border:1px solid var(--border);border-radius:6px;padding:4px 8px;font-size:12px;cursor:pointer}
select.sel:disabled,button.btn:disabled,label.chk.disabled{opacity:.45;cursor:not-allowed}
.kpis{display:grid;grid-template-columns:repeat(auto-fit,minmax(185px,1fr));gap:10px;margin-bottom:16px}
.kpi{background:var(--panel);border:1px solid var(--border);border-radius:10px;padding:12px 14px}
.kpi.ceiling{border-color:#254d70;background:linear-gradient(180deg,#16202a 0%,var(--panel) 100%)}
.kpi .lbl{color:var(--muted);font-size:11px;text-transform:uppercase;letter-spacing:.5px}
.kpi .val{font-size:24px;font-weight:700;margin:3px 0 2px;font-variant-numeric:tabular-nums}
.kpi.ceiling .val{color:var(--sky)}
.kpi .hint{color:var(--muted);font-size:11.5px}
.grid2{display:grid;grid-template-columns:1fr 1fr;gap:14px;margin-bottom:14px}
@media(max-width:960px){.grid2{grid-template-columns:1fr}}
.card{background:var(--panel);border:1px solid var(--border);border-radius:10px;padding:14px 16px;margin-bottom:14px}
.card-h{display:flex;flex-wrap:wrap;align-items:center;justify-content:space-between;gap:8px;margin-bottom:10px}
.card h2{margin:0;font-size:14px;font-weight:650}
.muted{color:var(--muted)}
.timeline-wrap{position:relative;width:100%;height:170px}
canvas#speedChart{width:100%;height:170px;display:block;border-radius:6px;background:#0d0c0c;border:1px solid var(--border)}
.tip{position:fixed;pointer-events:none;z-index:999;background:#0b0a0a;border:1px solid #44403c;color:var(--text);padding:6px 9px;border-radius:6px;font-size:11.5px;box-shadow:0 8px 24px rgba(0,0,0,.55);display:none;max-width:460px;word-break:break-all}
table{width:100%;border-collapse:collapse;font-size:12px;font-variant-numeric:tabular-nums}
th,td{padding:6px 8px;border-bottom:1px solid #262424;text-align:left}
th{color:var(--muted);font-weight:600;user-select:none}
th.sort{cursor:pointer}
th.sort:hover{color:var(--text)}
td.num,th.num{text-align:right}
.bar-cell{width:28%;min-width:110px}
.bar-bg{width:100%;height:9px;background:#262424;border-radius:5px;overflow:hidden}
.bar-fill{height:100%;border-radius:5px}
.toolbar{display:flex;flex-wrap:wrap;gap:8px;align-items:center}
input[type=search]{background:#0e0d0d;color:var(--text);border:1px solid var(--border);border-radius:6px;padding:5px 9px;font-size:12px;min-width:210px}
input[type=search]:focus{outline:1px solid var(--sky);border-color:var(--sky)}
button.btn{background:var(--panel2);color:var(--text);border:1px solid var(--border);border-radius:6px;padding:5px 10px;font-size:12px;cursor:pointer}
button.btn:hover:not(:disabled){border-color:#57534e;background:#292727}
button.btn.active{border-color:var(--sky);background:#162637;color:var(--sky)}
button.btn.primary{border-color:#265b37;background:#132a1b;color:var(--green)}
button.btn.warn{border-color:#6b460a;background:#2b1e08;color:var(--amber)}
.tree-row{display:flex;align-items:center;gap:8px;padding:4px 6px;border-radius:5px;font-size:12px;border-bottom:1px solid #1d1c1c}
.tree-row:hover{background:#232121}
.tree-row.match{background:#2c2512}
.twisty{width:14px;display:inline-block;text-align:center;color:var(--muted);cursor:pointer;user-select:none}
.tree-name{flex:1;min-width:0;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
.tree-pct{width:118px;text-align:right;font-variant-numeric:tabular-nums;color:var(--muted)}
.tree-bar{width:96px;height:8px;background:#262424;border-radius:4px;overflow:hidden}
.flame-wrap{position:relative;overflow-x:auto;background:#0d0c0c;border:1px solid var(--border);border-radius:6px;padding:8px;min-height:140px}
.fg-row{position:relative;height:21px;margin-bottom:2px}
.fg-node{position:absolute;top:0;height:20px;border-radius:3px;padding:0 5px;font-size:11px;line-height:20px;color:#0c0b0b;font-weight:600;overflow:hidden;text-overflow:ellipsis;white-space:nowrap;cursor:pointer;border:1px solid rgba(0,0,0,.35)}
.fg-node:hover{filter:brightness(1.14)}
.fg-node.dim{opacity:.28}
.fg-node.hit{outline:2px solid #fff;filter:brightness(1.2)}
.empty{padding:18px;text-align:center;color:var(--muted);font-style:italic}
.pill-dot{display:inline-block;width:9px;height:9px;border-radius:50%;margin-right:6px;vertical-align:middle}
</style>
</head>
<body>
<div class="wrap">
  <header>
    <div>
      <h1>GFX100S Emulator — Interactive Pipeline Profiler</h1>
      <div class="sub" id="metaLine">Loading report…</div>
    </div>
    <div class="badges" id="headerBadges"></div>
  </header>

  <section class="live-bar" id="liveControlBar">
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

  <section class="kpis" id="kpiCards"></section>

  <section class="card">
    <div class="card-h">
      <h2>Live Emulation Speed Timeline (Actual vs Max Achievable Ceiling)</h2>
      <div class="muted" id="timelineLegend">
        <span class="pill-dot" style="background:var(--green)"></span>Actual
        &nbsp;&nbsp;<span class="pill-dot" style="background:var(--sky)"></span>Max Achievable
        &nbsp;&nbsp;<span class="pill-dot" style="background:#57534e"></span>1.0x Real-Time
      </div>
    </div>
    <div class="timeline-wrap"><canvas id="speedChart"></canvas></div>
  </section>

  <section class="card">
    <div class="card-h">
      <h2>Tier 0 — Always-On Pipeline Stage Breakdown (Zero-Lock Exclusive Time)</h2>
      <div class="muted" id="stageMeta"></div>
    </div>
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

  <section class="card">
    <div class="card-h">
      <h2>Tier 2 — Interactive Call Tree &amp; Flame Graph</h2>
      <div class="toolbar">
        <button class="btn active" id="btnBoth">Split View</button>
        <button class="btn" id="btnFlame">Flame Graph</button>
        <button class="btn" id="btnTree">Call Tree</button>
        <input type="search" id="stackSearch" placeholder="Search / highlight frame…">
        <button class="btn" id="btnResetZoom">Reset Zoom</button>
        <span class="badge sky" id="matchBadge" style="display:none"></span>
      </div>
    </div>
    <div id="flameSection">
      <div class="muted" id="flameBreadcrumb" style="margin-bottom:6px;font-size:11.5px">Click any frame to zoom in.</div>
      <div class="flame-wrap" id="flameGraph"></div>
    </div>
    <div id="treeSection" style="margin-top:12px">
      <div id="callTree"></div>
    </div>
  </section>
</div>
<div class="tip" id="tip"></div>
<script id="fuji-profiler-data" type="application/json">__FUJI_PROFILER_JSON__</script>
<script>
(function(){
  const initialPayload = JSON.parse(document.getElementById('fuji-profiler-data').textContent);
  let R = initialPayload.report || {};
  let generatedAtLabel = initialPayload.generatedAtUtc || '';
  let hist = [];
  let mmioRows = [];
  let mmioSort = {k:'totalHits', dir:-1};
  let rootTree = {name:'root', totalSamples:0, selfSamples:0, children:[]};
  let zoomPath = [];
  let zoomNode = rootTree;
  let searchQuery = '';
  let hoverTimelineIdx = null;
  const expanded = new Set(['root']);
  const tip = document.getElementById('tip');
  const canvas = document.getElementById('speedChart');

  const STAGE_COLORS = {
    CPU_JIT:'#6fd38a', ISP_CMOS:'#7ab8eb', SCALER:'#4fd1c5', VPU:'#b794f4',
    RENDER:'#f472b6', IO_AUDIO:'#f59e0b', MMIO_SCHED:'#ef4444', PACER_IDLE:'#6b7280'
  };
  function esc(s){return String(s??'').replace(/[&<>"']/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;',"'":'&#39;'}[c]));}
  function fmt(n,d){return Number.isFinite(Number(n))?Number(n).toFixed(d):'0';}
  function showTip(ev,html){tip.innerHTML=html;tip.style.display='block';const x=Math.min(ev.clientX+14,window.innerWidth-320);const y=Math.min(ev.clientY+14,window.innerHeight-110);tip.style.left=x+'px';tip.style.top=y+'px';}
  function hideTip(){tip.style.display='none';}
  function frameColor(name){
    const l=String(name||'').toLowerCase();
    if(l.includes('pacer')||l.includes('park')||l.includes('sleep')||l.includes('waiter')) return '#9ca3af';
    if(l.includes('isp')||l.includes('liveview')||l.includes('cmos')||l.includes('vulkan')||l.includes('bayer')) return '#7ab8eb';
    if(l.includes('vpu')||l.includes('mali')||l.includes('h264')||l.includes('hevc')||l.includes('codec')) return '#b794f4';
    if(l.includes('scaler')||l.includes('face')||l.includes('uniresz')) return '#4fd1c5';
    if(l.includes('vglib')||l.includes('lcdc')||l.includes('render')||l.includes('display')) return '#f472b6';
    if(l.includes('dynarmic')||l.includes('cpu.')||l.includes('mmu')) return '#6fd38a';
    if(l.includes('sd')||l.includes('audio')||l.includes('dma')) return '#f59e0b';
    return '#fca5a5';
  }

  function resolveZoomPath(root, pathNames){
    if(!pathNames || !pathNames.length) return root;
    let cur = root;
    for(let i=1; i<pathNames.length; i++){
      const target = pathNames[i];
      const next = (cur.children||[]).find(c => String(c.name||'') === target);
      if(!next) return root;
      cur = next;
    }
    return cur;
  }

  function drawTimeline(hoverIdx){
    const rect = canvas.getBoundingClientRect();
    const dpr = window.devicePixelRatio || 1;
    const W = Math.max(300, Math.floor(rect.width));
    const H = 170;
    canvas.width = W * dpr; canvas.height = H * dpr;
    const ctx = canvas.getContext('2d');
    ctx.scale(dpr, dpr);
    ctx.fillStyle = '#0d0c0c'; ctx.fillRect(0,0,W,H);
    const padL=44, padR=14, padT=14, padB=24, pw=W-padL-padR, ph=H-padT-padB;
    let peak = 1.5;
    hist.forEach(p=>{ peak = Math.max(peak, Number(p.actualSpeed||0), Math.min(10, Number(p.maxAchievableSpeed||0))); });
    const yMax = Math.min(10, Math.max(1.5, peak * 1.15));
    const yOf = v => padT + ph * (1 - Math.max(0, Math.min(yMax, v)) / yMax);

    ctx.strokeStyle = '#242222'; ctx.lineWidth = 1;
    [0, 0.5, 1.0, Math.round(yMax*10)/10].forEach(gv=>{
      if(gv>yMax) return;
      const y = yOf(gv);
      ctx.beginPath(); ctx.moveTo(padL,y); ctx.lineTo(padL+pw,y); ctx.stroke();
      ctx.fillStyle = '#8b8680'; ctx.font = '10px ui-monospace,monospace';
      ctx.fillText(gv.toFixed(1)+'x', 4, y+3);
    });
    ctx.save(); ctx.strokeStyle='#57534e'; ctx.setLineDash([5,4]);
    const y1 = yOf(1.0); ctx.beginPath(); ctx.moveTo(padL,y1); ctx.lineTo(padL+pw,y1); ctx.stroke(); ctx.restore();

    if(hist.length < 2){
      ctx.fillStyle='#8b8680'; ctx.font='12px sans-serif';
      ctx.fillText('Collecting rolling speed samples…', padL+16, H/2);
      return;
    }
    const xOf = i => padL + (i / (hist.length - 1)) * pw;
    ctx.save(); ctx.strokeStyle='#7ab8eb'; ctx.lineWidth=1.6; ctx.setLineDash([4,3]);
    ctx.beginPath();
    hist.forEach((p,i)=>{ const x=xOf(i), y=yOf(Number(p.maxAchievableSpeed||0)); i?ctx.lineTo(x,y):ctx.moveTo(x,y); });
    ctx.stroke(); ctx.restore();

    ctx.strokeStyle='#6fd38a'; ctx.lineWidth=2.2;
    ctx.beginPath();
    hist.forEach((p,i)=>{ const x=xOf(i), y=yOf(Number(p.actualSpeed||0)); i?ctx.lineTo(x,y):ctx.moveTo(x,y); });
    ctx.stroke();

    if(hoverIdx!=null && hist[hoverIdx]){
      const p = hist[hoverIdx], x = xOf(hoverIdx);
      ctx.strokeStyle='#a8a29e'; ctx.lineWidth=1; ctx.beginPath(); ctx.moveTo(x,padT); ctx.lineTo(x,padT+ph); ctx.stroke();
      ctx.fillStyle='#6fd38a'; ctx.beginPath(); ctx.arc(x,yOf(Number(p.actualSpeed||0)),3.5,0,Math.PI*2); ctx.fill();
      ctx.fillStyle='#7ab8eb'; ctx.beginPath(); ctx.arc(x,yOf(Number(p.maxAchievableSpeed||0)),3.5,0,Math.PI*2); ctx.fill();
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
    if(!filtered.length){ tb.innerHTML='<tr><td colspan="7" class="empty">No MMIO page samples (start Tier 1 profiler to collect).</td></tr>'; return; }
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

  function renderFlame(){
    const el = document.getElementById('flameGraph');
    const total = Number(zoomNode.totalSamples||0);
    if(total <= 0){
      el.innerHTML = '<div class="empty">No Tier 2 stack samples captured (enable JVM Stack Sampling to populate Flame Graph &amp; Call Tree).</div>';
      document.getElementById('matchBadge').style.display='none';
      return;
    }
    const q = searchQuery.trim().toLowerCase();
    const matched = q ? matchScore(zoomNode, q) : 0;
    const mb = document.getElementById('matchBadge');
    if(q){ mb.style.display='inline-block'; mb.textContent='Matched: '+fmt((matched/total)*100,1)+'%'; }
    else { mb.style.display='none'; }

    const rows = [];
    const basePrefix = zoomPath.length ? zoomPath.slice() : [String(rootTree.name||'root')];
    function layout(node, depth, xPct, wPct, pathArr){
      if(wPct < 0.15) return;
      if(!rows[depth]) rows[depth] = [];
      rows[depth].push({node, xPct, wPct, pathArr});
      let cursor = xPct;
      const kids = (node.children||[]).slice().sort((a,b)=>(b.totalSamples||0)-(a.totalSamples||0));
      for(const c of kids){
        const cw = (Number(c.totalSamples||0) / total) * 100;
        layout(c, depth + 1, cursor, cw, pathArr.concat([String(c.name||'')]));
        cursor += cw;
      }
    }
    layout(zoomNode, 0, 0, 100, basePrefix);
    el.innerHTML = '';
    document.getElementById('flameBreadcrumb').textContent =
      'Zoom: ' + (zoomNode.name||'root') + ' (' + total + ' samples, ' + fmt((total/Math.max(1,rootTree.totalSamples||total))*100,1) + '% of root) — click any bar to zoom';
    for(let d=0; d<rows.length; d++){
      const rowDiv = document.createElement('div');
      rowDiv.className = 'fg-row';
      for(const item of (rows[d]||[])){
        const nd = item.node;
        const div = document.createElement('div');
        const hit = q && String(nd.name||'').toLowerCase().includes(q);
        div.className = 'fg-node' + (q ? (hit ? ' hit' : ' dim') : '');
        div.style.left = item.xPct.toFixed(3) + '%';
        div.style.width = Math.max(0.25, item.wPct).toFixed(3) + '%';
        div.style.background = frameColor(nd.name);
        const pct = (Number(nd.totalSamples||0) / total) * 100;
        div.textContent = nd.name + ' (' + pct.toFixed(1) + '%)';
        div.addEventListener('click', ()=>{
          zoomPath = item.pathArr;
          zoomNode = nd;
          renderFlame();
        });
        div.addEventListener('mousemove', ev=>{
          const selfPct = (Number(nd.selfSamples||0)/total)*100;
          showTip(ev, '<div class="mono"><b>'+esc(nd.name)+'</b></div>Total: <b>'+fmt(pct,2)+'%</b> ('+(nd.totalSamples||0)+')<br>Self: <b>'+fmt(selfPct,2)+'%</b> ('+(nd.selfSamples||0)+')');
        });
        div.addEventListener('mouseleave', hideTip);
        rowDiv.appendChild(div);
      }
      el.appendChild(rowDiv);
    }
  }

  function renderTree(){
    const el = document.getElementById('callTree');
    const rootTotal = Number(rootTree.totalSamples||0);
    if(rootTotal <= 0){
      el.innerHTML = '<div class="empty">No Tier 2 call tree data.</div>';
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
      const col = frameColor(node.name);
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

  function applyReport(nextReport, tsLabel){
    R = nextReport || {};
    if(tsLabel) generatedAtLabel = tsLabel;
    const S = R.speedStats || {};
    const SL = R.sliceMetrics || {};
    const MM = R.mmioMetrics || {};
    const SD = R.sliceDiagnostics || {};
    hist = Array.isArray(S.history) ? S.history : [];
    mmioRows = Array.isArray(R.topMmioPages) ? R.topMmioPages.slice() : [];
    rootTree = R.callTree || {name:'root', totalSamples:0, selfSamples:0, children:[]};
    zoomNode = resolveZoomPath(rootTree, zoomPath);
    if(zoomNode === rootTree) zoomPath = [];

    const ispBackend = R.ispBackend || (S.pipelineBreakdown && S.pipelineBreakdown.ispBackend) || 'NONE';
    document.getElementById('metaLine').textContent =
      'Updated ' + (generatedAtLabel||'') + ' • Window ' + fmt(R.wallSeconds,2) + 's • Samples ' + (R.totalSamples||0) +
      ' (interval ' + (R.sampleIntervalMs||20) + 'ms) • SMP-MT ' + (R.smpHostThreads?'ON':'OFF');
    const badges = [];
    const st = S.realtimeStatus || 'REALTIME_LOCKED';
    const stCls = st==='REALTIME_LOCKED'?'green':(st==='THROTTLED_BELOW_TARGET'?'amber':'sky');
    badges.push('<span class="badge '+stCls+'">'+esc(st)+'</span>');
    badges.push('<span class="badge '+(ispBackend==='VULKAN_GPU'?'green':'sky')+'">ISP: '+esc(ispBackend)+'</span>');
    badges.push('<span class="badge '+(R.active?'amber':'')+'">Tier 1: '+(R.active?'ACTIVE':'STOPPED')+'</span>');
    badges.push('<span class="badge">Tier 2 Stacks: '+(R.sampleStacks===false?'OFF (0 safepoints)':'ON')+'</span>');
    document.getElementById('headerBadges').innerHTML = badges.join('');

    const actual = Number(S.actualSpeed||R.realTimeRatio||0);
    const maxSpd = Number(S.maxAchievableSpeed||actual);
    const headroom = Number(S.headroomPercent||0);
    const mips = Number(S.effectiveMips||R.avgMips||0);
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
        const col = STAGE_COLORS[s.id] || '#7ab8eb';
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

    if(isHttpLive){
      document.getElementById('btnProfStart').disabled = !!R.active;
      document.getElementById('btnProfStop').disabled = !R.active;
    }

    drawTimeline(hoverTimelineIdx);
    renderMmio();
    renderFlame();
    renderTree();
  }

  // Event listeners for interactive widgets
  window.addEventListener('resize',()=>drawTimeline(hoverTimelineIdx));
  canvas.addEventListener('mousemove',ev=>{
    if(hist.length<2) return;
    const rect=canvas.getBoundingClientRect(), padL=44, padR=14, pw=rect.width-padL-padR;
    const frac=Math.max(0,Math.min(1,(ev.clientX-rect.left-padL)/Math.max(1,pw)));
    const idx=Math.round(frac*(hist.length-1));
    hoverTimelineIdx = idx;
    drawTimeline(idx);
    const p=hist[idx];
    showTip(ev, '<b>t='+(p.tMs||0)+' ms</b><br>Actual: <b>'+fmt(p.actualSpeed,3)+'x</b><br>Max Achievable: <b>'+fmt(p.maxAchievableSpeed,3)+'x</b><br>Target: '+(p.uncapped?'UNCAPPED':fmt(p.targetSpeed,2)+'x'));
  });
  canvas.addEventListener('mouseleave',()=>{hoverTimelineIdx=null;drawTimeline(null);hideTip();});

  document.querySelectorAll('#mmioTable th.sort').forEach(th=>th.addEventListener('click',()=>{
    const k=th.dataset.k;
    if(mmioSort.k===k) mmioSort.dir=-mmioSort.dir; else mmioSort={k,dir:-1};
    renderMmio();
  }));
  document.getElementById('mmioSearch').addEventListener('input', renderMmio);
  document.getElementById('stackSearch').addEventListener('input', e=>{ searchQuery = e.target.value||''; renderFlame(); renderTree(); });
  document.getElementById('btnResetZoom').addEventListener('click', ()=>{ zoomPath = []; zoomNode = rootTree; renderFlame(); });
  function setMode(m){
    document.getElementById('flameSection').style.display = (m==='tree')?'none':'block';
    document.getElementById('treeSection').style.display = (m==='flame')?'none':'block';
    ['btnBoth','btnFlame','btnTree'].forEach(id=>document.getElementById(id).classList.remove('active'));
    document.getElementById(m==='both'?'btnBoth':(m==='flame'?'btnFlame':'btnTree')).classList.add('active');
  }
  document.getElementById('btnBoth').addEventListener('click',()=>setMode('both'));
  document.getElementById('btnFlame').addEventListener('click',()=>setMode('flame'));
  document.getElementById('btnTree').addEventListener('click',()=>setMode('tree'));

  // Live Auto-Refresh & Remote Control Wiring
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

  let livePaused = false;
  let pollTimer = null;
  let pollInFlight = false;
  let pollCount = 0;
  let lastPollErr = false;

  function updateLiveChrome(){
    if(!isHttpLive){
      liveBadge.className = 'badge';
      liveDot.className = 'live-dot';
      liveText.textContent = 'Offline Snapshot';
      liveStatus.textContent = 'Saved HTML file — live polling disabled';
      [chkAuto, selInt, btnPause, btnRefreshNow, chkStacks, btnStart, btnStop, btnReset].forEach(el=>{ el.disabled = true; });
      document.getElementById('lblAutoRefresh').classList.add('disabled');
      document.getElementById('lblSampleStacks').classList.add('disabled');
      return;
    }
    const activeAuto = chkAuto.checked && !livePaused;
    if(lastPollErr){
      liveBadge.className = 'badge amber';
      liveDot.className = 'live-dot warn';
      liveText.textContent = 'RECONNECTING…';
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
      const resp = await fetch('/api/profiler/report', {cache:'no-store', headers:{'Accept':'application/json'}});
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
    if(isHttpLive && chkAuto.checked && !livePaused){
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
      if(data && typeof data === 'object' && ('speedStats' in data || 'sliceMetrics' in data)){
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
    btnReset.addEventListener('click', ()=>sendControlPost('/api/profiler/reset', {}));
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
