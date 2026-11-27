#pragma once
// Self-contained web console: no CDN, no external assets, no build step.
// Served by WsServer on GET /. Uses only the JSON APIs from server.hpp.
#include <string>

namespace wd {
namespace server {
namespace console {

inline const char* page() {
    return R"HTML(<!doctype html>
<html lang="zh-CN">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>idge 设备管理平台</title>
<style>
:root{color-scheme:light;--bg:#f5f6f8;--card:#fff;--line:#e5e7eb;--text:#1f2329;--muted:#6b7280;--blue:#185FA5;--green:#16a34a;--red:#dc2626;--amber:#d97706}
*{box-sizing:border-box}
body{margin:0;padding:22px 26px 60px;background:var(--bg);color:var(--text);font:14px/1.55 -apple-system,"Segoe UI","Microsoft YaHei",sans-serif}
h1{font-size:21px;font-weight:600;margin:0 0 3px}
.sub{color:var(--muted);font-size:13px;margin-bottom:18px}
.bar{display:flex;gap:12px;flex-wrap:wrap;align-items:center;margin-bottom:18px}
.stat{background:var(--card);border:1px solid var(--line);border-radius:10px;padding:10px 18px;min-width:118px}
.stat b{display:block;font-size:22px;font-weight:600;line-height:1.2}
.stat span{font-size:12px;color:var(--muted)}
.spacer{flex:1}
button,select,input,textarea{font:13px/1.5 inherit;border:1px solid #d1d5db;border-radius:8px;padding:7px 10px;background:#fff;color:var(--text)}
button{cursor:pointer;background:var(--blue);color:#fff;border-color:var(--blue)}
button.ghost{background:#fff;color:var(--blue)}
button.sm{padding:4px 9px;font-size:12px}
button:hover{opacity:.86}
button:disabled{opacity:.45;cursor:not-allowed}
.grid{display:grid;grid-template-columns:repeat(auto-fill,minmax(330px,1fr));gap:14px}
.dcard{background:var(--card);border:1px solid var(--line);border-radius:12px;padding:15px;cursor:pointer;transition:box-shadow .15s,border-color .15s}
.dcard:hover{box-shadow:0 3px 14px rgba(0,0,0,.08);border-color:#c7d2fe}
.dcard.sel{border-color:var(--blue);box-shadow:0 0 0 1px var(--blue)}
.dhead{display:flex;justify-content:space-between;align-items:center;gap:8px;margin-bottom:9px}
.dname{font-weight:600;font-size:15px;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
.badge{font-size:11px;padding:2px 8px;border-radius:10px;white-space:nowrap}
.badge.on{background:#dcfce7;color:#166534}.badge.off{background:#f3f4f6;color:#6b7280}
.dot{display:inline-block;width:8px;height:8px;border-radius:50%;margin-right:5px}
.dot.on{background:var(--green)}.dot.off{background:#9ca3af}
.kv{display:grid;grid-template-columns:auto 1fr;gap:2px 10px;font-size:12px;color:var(--muted);margin-bottom:8px}
.kv b{color:var(--text);font-weight:500}
.metric{margin:6px 0}
.metric .lbl{display:flex;justify-content:space-between;font-size:12px;color:var(--muted);margin-bottom:2px}
.track{height:6px;background:#eef0f3;border-radius:3px;overflow:hidden}
.fill{height:100%;border-radius:3px;background:var(--blue);transition:width .4s}
.fill.warn{background:var(--amber)}.fill.hot{background:var(--red)}
canvas{width:100%;height:88px;display:block;margin-top:8px;background:#fafbfc;border:1px solid #eef0f3;border-radius:6px}
.panel{background:var(--card);border:1px solid var(--line);border-radius:12px;padding:18px;margin-top:16px}
.panel h2{font-size:15px;font-weight:600;margin:0 0 12px;display:flex;justify-content:space-between;align-items:center}
.row{display:flex;gap:10px;flex-wrap:wrap;align-items:flex-end;margin-bottom:10px}
label{font-size:12px;color:var(--muted);display:block;margin-bottom:4px}
textarea{width:100%;min-height:110px;font-family:Consolas,Monaco,monospace;resize:vertical}
pre{background:#f8fafc;border:1px solid #eef0f3;border-radius:8px;padding:10px;max-height:280px;overflow:auto;font-size:12px;margin:0;white-space:pre-wrap;word-break:break-all}
table{width:100%;border-collapse:collapse;font-size:12.5px}
th,td{padding:7px 9px;text-align:left;border-bottom:1px solid #f0f1f3;white-space:nowrap}
th{color:var(--muted);font-weight:500}
.hint{color:var(--muted);font-size:12px;margin-top:6px}
.ok{color:var(--green)}.bad{color:var(--red)}.amber{color:var(--amber)}
.empty{color:var(--muted);text-align:center;padding:30px;font-size:13px}
.tabs{display:flex;gap:4px;margin-bottom:12px;border-bottom:1px solid var(--line)}
.tab{padding:7px 13px;cursor:pointer;font-size:13px;color:var(--muted);border-bottom:2px solid transparent}
.tab.act{color:var(--blue);border-bottom-color:var(--blue);font-weight:600}
.hide{display:none}
.st-sent{color:var(--muted)}.st-acked{color:var(--blue)}.st-progress{color:var(--amber)}.st-done{color:var(--green)}.st-failed{color:var(--red)}
@media(max-width:720px){body{padding:14px}.stat{min-width:90px}}
</style>
</head>
<body>
<h1>idge 设备管理平台</h1>
<div class="sub">WebSocket 长连接 · 心跳 / 配置 / 模型 / 版本更新 &nbsp;·&nbsp; 单端口同服</div>

<div class="bar">
  <div class="stat"><b id="sAll">0</b><span>设备总数</span></div>
  <div class="stat"><b id="sOn" class="ok">0</b><span>在线</span></div>
  <div class="stat"><b id="sOff" class="bad">0</b><span>离线</span></div>
  <div class="spacer"></div>
  <button class="ghost sm" onclick="refresh()">立即刷新</button>
  <label style="margin:0"><input type="checkbox" id="auto" checked style="vertical-align:middle"> 自动</label>
</div>

<div class="grid" id="cards"></div>

<div class="panel" id="detailPanel">
  <h2>设备详情 <span id="detailName" style="font-weight:400;color:#6b7280;font-size:13px"></span></h2>
  <div id="noSel" class="empty">点击上方设备卡片查看详情、下发言令</div>
  <div id="detail" class="hide">
    <div class="tabs">
      <div class="tab act" data-t="overview" onclick="tab('overview')">实时状态</div>
      <div class="tab" data-t="config" onclick="tab('config')">配置</div>
      <div class="tab" data-t="cmd" onclick="tab('cmd')">下发指令</div>
      <div class="tab" data-t="history" onclick="tab('history')">心跳历史</div>
    </div>

    <div id="t-overview">
      <div class="kv" id="overviewKV"></div>
      <canvas id="chart" width="600" height="88"></canvas>
      <div class="hint">CPU 使用率（最近若干心跳）</div>
    </div>

    <div id="t-config" class="hide">
      <div class="row">
        <button class="sm" onclick="fetchConfig()">从设备重新拉取</button>
        <span class="hint" id="cfgTip">配置为脱敏快照，密码显示为 ***</span>
      </div>
      <textarea id="cfgText" spellcheck="false"></textarea>
      <div class="row" style="margin-top:10px">
        <label style="margin:0">配置版本号 <input id="cfgVer" placeholder="v1.2.4" style="width:120px"></label>
        <label style="margin:0;align-self:flex-end"><input type="checkbox" id="cfgRestart" checked style="vertical-align:middle"> 写入后重启 Qt</label>
        <button class="sm" onclick="sendCfgSet()">下发配置</button>
      </div>
      <div class="hint" id="cfgResult"></div>
    </div>

    <div id="t-cmd" class="hide">
      <div class="row">
        <div><label>消息类型</label><select id="cmdType" onchange="fillSample()">
          <option value="cfg_get">cfg_get 查询配置</option>
          <option value="cfg_set">cfg_set 修改配置</option>
          <option value="model_update">model_update 模型更新</option>
          <option value="ota_cmd">ota_cmd 版本更新</option>
          <option value="app_restart">app_restart 重启 Qt</option>
          <option value="ping">ping 链路探测</option>
          <option value="device_alarm">device_alarm 告警</option>
        </select></div>
        <div style="align-self:flex-end"><button class="ghost sm" onclick="fillSample()">填充示例</button></div>
        <div style="align-self:flex-end"><button class="sm" onclick="sendCmd()">下发</button></div>
      </div>
      <label>data（JSON）</label>
      <textarea id="cmdData" spellcheck="false">{}</textarea>
      <div class="hint" id="cmdResult"></div>
      <h2 style="margin-top:18px">命令跟踪 <span class="hint">按 msg_id 关联 ack / progress / result</span></h2>
      <table><thead><tr><th>时间</th><th>类型</th><th>msg_id</th><th>状态</th><th>进度</th><th>详情</th></tr></thead><tbody id="cmdRows"></tbody></table>
    </div>

    <div id="t-history" class="hide">
      <table><thead><tr><th>时间</th><th>CPU</th><th>内存(已用/总量 MB)</th><th>NPU</th></tr></thead><tbody id="hisRows"></tbody></table>
    </div>
  </div>
</div>

<div class="panel">
  <h2>设备消息日志 <button class="ghost sm" onclick="clearLogView()">清空视图</button></h2>
  <pre id="log">（暂无）</pre>
</div>

<script>
var devices=[],selected='',detail=null,curTab='overview',logStop=false;
function $(id){return document.getElementById(id);}
function n(v,d){return (v===undefined||v===null)?d:v;}
function fmt(v,d){return (typeof v==='number')?v.toFixed(d===undefined?1:d):'-';}
function ago(ms){if(!ms)return '-';var s=Math.max(0,Math.floor((Date.now()-ms)/1000));if(s<60)return s+'s 前';if(s<3600)return Math.floor(s/60)+'m 前';return Math.floor(s/3600)+'h 前';}
function esc(s){return String(s==null?'':s).replace(/[&<>"]/g,function(c){return {'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;'}[c];});}
function pctColor(v){return v>=85?'hot':(v>=65?'warn':'');}
function meter(label,used,total,unit){
  var p=total>0?Math.min(100,used/total*100):0;
  return '<div class="metric"><div class="lbl"><span>'+label+'</span><span>'+fmt(used,0)+' / '+fmt(total,0)+' '+unit+' ('+fmt(p,0)+'%)</span></div>'+
         '<div class="track"><div class="fill '+pctColor(p)+'" style="width:'+p+'%"></div></div></div>';
}
function refresh(){
  fetch('/api/devices').then(function(r){return r.json();}).then(function(list){
    devices=list||[];
    $('sAll').textContent=devices.length;
    var on=0;devices.forEach(function(d){if(d.online)on++;});
    $('sOn').textContent=on;$('sOff').textContent=devices.length-on;
    var g=$('cards');g.innerHTML='';
    if(!devices.length){g.innerHTML='<div class="empty" style="grid-column:1/-1">等待设备接入…</div>';}
    devices.forEach(function(d){
      var s=d.status||{},c=document.createElement('div');
      c.className='dcard'+(d.dev_id===selected?' sel':'');
      c.onclick=function(){select(d.dev_id);};
      var name=d.alias||d.dev_id;
      c.innerHTML='<div class="dhead"><div class="dname" title="'+esc(d.dev_id)+'">'+
        '<span class="dot '+(d.online?'on':'off')+'"></span>'+esc(name)+'</div>'+
        '<span class="badge '+(d.online?'on':'off')+'">'+(d.online?'在线':'离线')+'</span></div>'+
        '<div class="kv"><span>系统 / 应用</span><b>'+esc(n(s.sys_version,'-'))+' / '+esc(n(s.app_version,'-'))+'</b>'+
        '<span>Qt 运行</span><b>'+(s.app_running?'<span class="ok">是</span>':'<span class="bad">否</span>')+
        ' · 重启 '+(n(s.app_restart_count,0))+' 次'+(s.updating?' · <span class="amber">更新中</span>':'')+'</b>'+
        '<span>最后心跳</span><b>'+ago(d.last_seen_ms)+'</b></div>'+
        meter('CPU',fmt(s.cpu_usage,0),100,'%')+
        meter('内存',s.mem_used_mb||0,s.mem_total_mb||0,'MB')+
        (s.npu_available?meter('NPU',fmt(s.npu_usage,0),100,'%'):'')+
        meter('磁盘',s.disk_used_gb||0,s.disk_total_gb||0,'GB');
      g.appendChild(c);
    });
    if(selected)loadDetail(selected);
  }).catch(function(){});
  if(!logStop)fetchLog();
}
function fetchLog(){
  fetch('/api/log').then(function(r){return r.json();}).then(function(j){
    var lines=j.lines||[];var e=$('log');
    e.textContent=lines.length?lines.join('\n'):'（暂无）';
    e.scrollTop=e.scrollHeight;
  }).catch(function(){});
}
function clearLogView(){$('log').textContent='（已清空视图）';logStop=true;setTimeout(function(){logStop=false;},3000);}
function select(id){selected=id;curTab='overview';loadDetail(id);
  Array.prototype.forEach.call(document.querySelectorAll('.dcard'),function(c){c.classList.remove('sel');});
  event.currentTarget&&event.currentTarget.classList.add('sel');
}
function loadDetail(id){
  fetch('/api/detail?dev_id='+encodeURIComponent(id)).then(function(r){return r.json();}).then(function(j){
    if(!j.found)return;detail=j;
    $('noSel').classList.add('hide');$('detail').classList.remove('hide');
    $('detailName').textContent=j.alias?('· '+j.alias+' ('+j.dev_id+')'):('· '+j.dev_id);
    var s=j.status||{};
    $('overviewKV').innerHTML=
      '<span>设备 ID</span><b>'+esc(j.dev_id)+'</b>'+
      '<span>接入地址</span><b>'+esc(j.peer)+'</b>'+
      '<span>系统版本</span><b>'+esc(n(s.sys_version,'-'))+'</b>'+
      '<span>应用版本</span><b>'+esc(n(s.app_version,'-'))+'</b>'+
      '<span>配置版本</span><b>'+esc(n(s.config_version,'-'))+'</b>'+
      '<span>开机时长</span><b>'+fmt(n(s.uptime_s,0),0)+' s</b>'+
      '<span>Qt 运行</span><b>'+(s.app_running?'是':'否')+'</b>'+
      '<span>更新中</span><b>'+(s.updating?'是':'否')+'</b>'+
      '<span>模型</span><b>'+((s.models||[]).length)+' 个</b>';
    $('cfgText').value=Object.keys(j.config||{}).length?JSON.stringify(j.config,null,2):'{}';
    renderChart(j.history||[]);renderHis(j.history||[]);renderCmd(j.commands||[]);
  }).catch(function(){});
}
function renderChart(h){
  var c=$('chart'),x=c.getContext('2d'),W=c.width,H=c.height;
  x.clearRect(0,0,W,H);
  if(h.length<2){x.fillStyle='#9ca3af';x.font='12px sans-serif';x.fillText('心跳样本不足，暂无法绘制曲线',12,26);return;}
  x.strokeStyle='#eef0f3';x.lineWidth=1;
  for(var g=1;g<4;g++){x.beginPath();x.moveTo(0,H*g/4);x.lineTo(W,H*g/4);x.stroke();}
  var step=W/(h.length-1);x.beginPath();x.strokeStyle='#185FA5';x.lineWidth=2;
  h.forEach(function(s,i){var y=H-4-(Math.min(100,s.cpu)/100)*(H-10);
    if(i===0)x.moveTo(0,y);else x.lineTo(i*step,y);});
  x.stroke();x.lineTo(W,H);x.lineTo(0,H);x.closePath();
  x.fillStyle='rgba(24,95,165,.08)';x.fill();
}
function renderHis(h){
  var b=$('hisRows');b.innerHTML='';
  h.slice().reverse().forEach(function(s){
    var tr=document.createElement('tr');
    tr.innerHTML='<td>'+new Date(s.ts).toLocaleTimeString()+'</td><td>'+fmt(s.cpu)+'%</td><td>'+
      fmt(s.mem_used_mb,0)+' / '+fmt(s.mem_total_mb,0)+'</td><td>'+(s.npu_available?fmt(s.npu)+'%':'-')+'</td>';
    b.appendChild(tr);
  });
  if(!h.length)b.innerHTML='<tr><td colspan="4" class="empty">暂无心跳历史</td></tr>';
}
function renderCmd(cmds){
  var b=$('cmdRows');b.innerHTML='';
  cmds.slice().reverse().forEach(function(c){
    var tr=document.createElement('tr');
    var st=c.state==='done'?'成功':(c.state==='failed'?'失败':(c.state==='acked'?'已应答':(c.state==='progress'?'进行中':'已发送')));
    tr.innerHTML='<td>'+new Date(c.sent_ms).toLocaleTimeString()+'</td><td>'+esc(c.msg_type)+'</td><td>'+
      esc(c.msg_id)+'</td><td class="st-'+esc(c.state)+'">'+st+'</td><td>'+
      (c.state==='progress'?fmt(c.progress)+'%':'-')+'</td><td title="'+esc(c.detail)+'">'+esc(c.detail||'-')+'</td>';
    b.appendChild(tr);
  });
  if(!cmds.length)b.innerHTML='<tr><td colspan="6" class="empty">该设备暂无下发记录</td></tr>';
}
function tab(t){
  curTab=t;
  ['overview','config','cmd','history'].forEach(function(k){
    $('t-'+k).classList.toggle('hide',k!==t);
  });
  Array.prototype.forEach.call(document.querySelectorAll('.tab'),function(el){
    el.classList.toggle('act',el.getAttribute('data-t')===t);
  });
}
function fetchConfig(){
  if(!selected)return;
  $('cfgTip').textContent='拉取中…';
  fetch('/api/send',{method:'POST',headers:{'Content-Type':'application/json'},
    body:JSON.stringify({dev_id:selected,msg_type:'cfg_get',data:{}})})
   .then(function(r){return r.json();}).then(function(j){
      $('cfgTip').textContent=j.ok?('已下发 cfg_get，请查看日志，稍后自动刷新'):('失败: '+(j.error||''));
      setTimeout(function(){if(selected)loadDetail(selected);},2500);
   });
}
function sendCfgSet(){
  if(!selected)return;
  var cfg;try{cfg=JSON.parse($('cfgText').value||'{}');}catch(e){$('cfgResult').textContent='配置不是合法 JSON: '+e.message;return;}
  var data={config:cfg,version:$('cfgVer').value||'custom',restart:$('cfgRestart').checked};
  fetch('/api/send',{method:'POST',headers:{'Content-Type':'application/json'},
    body:JSON.stringify({dev_id:selected,msg_type:'cfg_set',data:data})})
   .then(function(r){return r.json();}).then(function(j){
      $('cfgResult').innerHTML=j.ok?('<span class="ok">已下发</span> · msg_id '+esc(j.msg_id)):('<span class="bad">失败: '+esc(j.error||'')+'</span>');
      setTimeout(function(){if(selected)loadDetail(selected);},1500);
   });
}
function fillSample(){
  var t=$('cmdType').value,o={};
  if(t==='cfg_set')o={restart:true,version:'v1.2.4',patch:{video:{renderMode:'auto'}}};
  else if(t==='model_update')o={version:'v2.1',items:[{id:'home-yolo',path:'model/yolo11n.rknn',url:'http://192.168.2.100:8000/yolo11n.rknn',md5:'',size:0}]};
  else if(t==='ota_cmd')o={new_version:'v1.2.4',download_url:'https://example.com/idge.tar.gz',file_md5:'',file_size:0,target_path:'build/idge',force:false};
  else if(t==='device_alarm')o={level:'warn',text:'demo alarm from console'};
  $('cmdData').value=JSON.stringify(o,null,2);
}
function sendCmd(){
  if(!selected){$('cmdResult').textContent='请先选择设备';return;}
  var t=$('cmdType').value,d;
  try{d=JSON.parse($('cmdData').value||'{}');}catch(e){$('cmdResult').textContent='data 不是合法 JSON: '+e.message;return;}
  fetch('/api/send',{method:'POST',headers:{'Content-Type':'application/json'},
    body:JSON.stringify({dev_id:selected,msg_type:t,data:d})})
   .then(function(r){return r.json();}).then(function(j){
      $('cmdResult').innerHTML=j.ok?('<span class="ok">已下发 '+t+'</span> · msg_id '+esc(j.msg_id)):('<span class="bad">失败: '+esc(j.error||'')+'</span>');
      setTimeout(function(){if(selected)loadDetail(selected);},1500);
   });
}
setInterval(function(){if($('auto').checked)refresh();},2000);
refresh();
</script>
</body>
</html>
)HTML";
}

} // namespace console
} // namespace server
} // namespace wd
