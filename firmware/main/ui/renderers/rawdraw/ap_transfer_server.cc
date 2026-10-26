/**
 * @file ap_transfer_server.cc
 * @brief WiFi AP + HTTP Server implementation for image transfer
 */

#include "ap_transfer_server.h"
#include "board.h"
#include "boards/zectrix-s3-epaper-4.2/config.h"
#include "common/battery_stats.h"
#include "common/data_source.h"
#include "common/httpd_helpers.h"
#include "common/photo_storage.h"
#include "settings.h"
#include "ui/page_config.h"
#include "ui/rawdraw_ui_manager.h"
#include "widgets/widget_registry.h"
#include "wifi_manager.h"

#include <esp_log.h>
#include <esp_wifi.h>
#include <esp_event.h>
#include <esp_netif.h>
#include <esp_mac.h>
#include <esp_timer.h>
#include <esp_err.h>
#include <esp_sleep.h>
#include <esp_system.h>
#include <esp_app_desc.h>
#include <lwip/ip_addr.h>
#include <cJSON.h>

#include <cctype>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <new>
#include <string>
#include <utility>

namespace rawdraw {

namespace {
static const char* kTag = "ApTransferServer";

// AP configuration
constexpr const char* kApSsid = "InkScreen-AP";
constexpr const char* kApPassword = "12345678";
constexpr const char* kApIp = "192.168.4.1";
constexpr const char* kGalleryNamespace = "gallery";
// Number of httpd_register_uri_handler calls in StartHttpServer below.
constexpr size_t kCoreUriHandlerCount = 17;
constexpr const char* kSlideshowIntervalKey = "slide_min";

// Screen dimensions
constexpr int kScreenWidth = 400;
constexpr int kScreenHeight = 300;
constexpr size_t kImage1bppSize = kScreenWidth * kScreenHeight / 8;
constexpr size_t kImage2bppSize = kScreenWidth * kScreenHeight * 2 / 8;

// Top menu shared by every web UI page: each page loads /nav.js first thing
// in <body>. NavJsHandler prepends `window.SG_LINKS=[...]` (core pages plus
// every widget's web_path, in the device's page order) so menu and overview
// always match the build and config.
const char kNavJs[] = R"JS(
(function(){var p=location.pathname,h='';
SG_LINKS.forEach(function(l){h+='<a href="'+l.path+'"'+(l.path===p?' class="on"':'')+'>'+l.title+'</a>'});
var st=document.createElement('style');
st.textContent='.sgnav{display:flex;gap:4px;overflow-x:auto;background:#111;padding:8px 10px}.sgnav a{color:#fff;text-decoration:none;font:700 13px -apple-system,BlinkMacSystemFont,"Segoe UI",sans-serif;padding:6px 10px;border-radius:4px;white-space:nowrap}.sgnav a.on{background:#ffd900;color:#111}';
document.head.appendChild(st);
document.currentScript.insertAdjacentHTML('afterend','<nav class="sgnav">'+h+'</nav>')})();
)JS";

// Root page: a card per web UI page plus a live device summary.
const char kOverviewHtml[] = R"HTML(
<!DOCTYPE html><html><head><meta charset="UTF-8"><title>Slowglass</title>
<meta name="viewport" content="width=device-width,initial-scale=1,maximum-scale=1">
<style>
*{box-sizing:border-box}body{margin:0;background:#ece8dc;color:#171717;font-family:-apple-system,BlinkMacSystemFont,"Segoe UI",sans-serif;font-size:14px}.app{max-width:440px;margin:0 auto;padding:12px}.brand{font-weight:800;font-size:18px;margin-bottom:10px}.panel{background:#fff;border:2px solid #111;border-radius:6px;box-shadow:3px 3px 0 #111;margin-bottom:12px;padding:12px}a.panel{display:block;color:inherit;text-decoration:none}h2{font-size:15px;margin:0 0 4px}.muted{color:#555;line-height:1.4}table{width:100%;border-collapse:collapse}td{padding:3px 0}td:first-child{color:#555;width:45%}td:last-child{font-weight:700}
</style></head><body><script src="/nav.js"></script><main class="app">
<div class="brand">Slowglass</div>
<div class="panel"><table id="sum"><tr><td>Loading...</td></tr></table></div>
<div id="cards"></div>
<script>
SG_LINKS.forEach(function(l){if(l.path==='/')return;var a=document.createElement('a'),t=document.createElement('h2'),d=document.createElement('div');
a.className='panel';a.href=l.path;t.textContent=l.title;d.className='muted';d.textContent=l.summary;a.appendChild(t);a.appendChild(d);
document.getElementById('cards').appendChild(a)});
function rows(list){var t=document.getElementById('sum');t.innerHTML='';list.forEach(function(r){
var tr=document.createElement('tr'),a=document.createElement('td'),b=document.createElement('td');
a.textContent=r[0];b.textContent=r[1];tr.appendChild(a);tr.appendChild(b);t.appendChild(tr)})}
fetch('/api/device').then(function(r){return r.json()}).then(function(d){
rows([['Power',d.power==='battery'?'Battery':'USB'],['Battery',d.battery_pct>=0?d.battery_pct+'%':'?'],
['Home page',SG_HOME],['Apps menu on device',SG_APPS.join(', ')],['Firmware',d.firmware]])
}).catch(function(){rows([['Status','Device unreachable']])});
</script></main></body></html>
)HTML";

// Device status and battery-run log, served at /device. Pure client of
// /api/device. The battery run is recorded while unplugged and read back here
// once on USB, since the web server only runs on USB.
const char kDeviceHtml[] = R"HTML(
<!DOCTYPE html><html><head><meta charset="UTF-8"><title>Device Status</title>
<meta name="viewport" content="width=device-width,initial-scale=1,maximum-scale=1">
<style>
*{box-sizing:border-box}body{margin:0;background:#ece8dc;color:#171717;font-family:-apple-system,BlinkMacSystemFont,"Segoe UI",sans-serif;font-size:14px}.app{max-width:440px;margin:0 auto;padding:12px}.top{display:flex;align-items:center;justify-content:space-between;margin-bottom:10px}.brand{font-weight:800;font-size:18px}.btn{border:2px solid #111;background:#fff;color:#111;border-radius:5px;padding:6px 10px;font-weight:800;font-size:13px;box-shadow:2px 2px 0 #111;text-decoration:none}.panel{background:#fff;border:2px solid #111;border-radius:6px;box-shadow:3px 3px 0 #111;margin-bottom:12px;padding:12px}h2{font-size:15px;margin:0 0 8px}table{width:100%;border-collapse:collapse}td{padding:4px 0;vertical-align:top}td:first-child{color:#555;width:45%}td:last-child{font-weight:700;font-variant-numeric:tabular-nums}.hint{color:#555;font-size:12px;margin-top:8px;line-height:1.45}.err{color:#c81e1e;font-weight:700}
</style></head><body><script src="/nav.js"></script><main class="app">
<div class="top"><div class="brand">Device Status</div></div>
<div class="panel"><h2>Now</h2><table id="now"><tr><td>Loading...</td></tr></table>
<div class="hint">On USB the battery reads high while charging.</div></div>
<div class="panel"><h2>Battery run</h2><table id="run"><tr><td>Loading...</td></tr></table>
<div class="hint">Recorded while unplugged: starts when USB is pulled, ends when it is plugged back in.</div></div>
<script>
function rows(id,list){var t=document.getElementById(id);t.innerHTML='';list.forEach(function(r){
var tr=document.createElement('tr'),a=document.createElement('td'),b=document.createElement('td');
a.textContent=r[0];b.textContent=r[1];tr.appendChild(a);tr.appendChild(b);t.appendChild(tr)})}
function dur(s){s=Math.max(0,Math.round(s));var d=Math.floor(s/86400),h=Math.floor(s%86400/3600),m=Math.floor(s%3600/60);
return d?d+'d '+h+'h':h?h+'h '+m+'m':m+'m '+(s%60)+'s'}
function when(e){return e?new Date(e*1000).toLocaleString():'unknown'}
function bat(p,mv){return (p>=0?p+'%':'?')+(mv>0?' \u00b7 '+(mv/1000).toFixed(2)+' V':'')}
fetch('/api/device').then(function(r){return r.json()}).then(function(j){
rows('now',[['Power',j.power==='battery'?'Battery':'USB ('+j.charge+')'],['Battery',bat(j.battery_pct,j.battery_mv)],
['Uptime',dur(j.uptime_s)],['Last reset',j.reset_reason],['WiFi signal',j.rssi?j.rssi+' dBm':'-'],
['Free memory',Math.round(j.heap_free/1024)+' KB'],['Device time',when(j.time)],['Firmware',j.firmware]]);
var r=j.run;if(!r.start&&!r.last&&!r.wakes_timer&&!r.wakes_button&&!r.active){rows('run',[['Status','No battery run recorded yet']]);return}
var span=(r.start&&r.last)?r.last-r.start:0,drop=r.start_pct-r.last_pct,wakes=r.wakes_timer+r.wakes_button,list=[
['Status',r.active?'In progress':'Ended'],['Unplugged',when(r.start)],['Plugged in',r.active?'-':when(r.end)],
['Last reading',when(r.last)],['Duration',span?dur(span):'unknown'],
['Battery',bat(r.start_pct,r.start_mv)+' \u2192 '+bat(r.last_pct,r.last_mv)]];
if(span>3600&&drop>0){var perDay=drop/(span/86400);list.push(['Drain',perDay.toFixed(1)+'% per day']);
list.push(['Full charge lasts','~'+Math.round(100/perDay)+' days'])}
list.push(['Wakes',r.wakes_timer+' timer, '+r.wakes_button+' button']);
if(span)list.push(['Wakes per hour',(wakes/(span/3600)).toFixed(1)]);
list.push(['Time awake',dur(r.awake_s)+(span?' ('+(100*r.awake_s/span).toFixed(1)+'%)':'')]);
if(wakes)list.push(['Average wake',Math.round(r.awake_s/wakes)+' s']);
rows('run',list)}).catch(function(){document.getElementById('now').innerHTML='<tr><td class="err">Device unreachable</td></tr>'})
</script></main></body></html>
)HTML";

const char* ResetReasonName(esp_reset_reason_t reason) {
    switch (reason) {
        case ESP_RST_POWERON: return "power on";
        case ESP_RST_EXT: return "external";
        case ESP_RST_SW: return "software";
        case ESP_RST_PANIC: return "crash";
        case ESP_RST_INT_WDT:
        case ESP_RST_TASK_WDT:
        case ESP_RST_WDT: return "watchdog";
        case ESP_RST_DEEPSLEEP: return "deep sleep wake";
        case ESP_RST_BROWNOUT: return "brownout";
        case ESP_RST_USB: return "USB";
        default: return "other";
    }
}

// Embedded HTML. Kept self-contained because the ESP-IDF HTTP server serves
// this page from flash while the device is in AP mode.
const char kUploadHtml[] = R"HTML(
<!DOCTYPE html><html><head><meta charset="UTF-8"><title>InkScreen Transfer</title>
<meta name="viewport" content="width=device-width,initial-scale=1,maximum-scale=1">
<style>
*{box-sizing:border-box}body{margin:0;background:#ece8dc;color:#171717;font-family:-apple-system,BlinkMacSystemFont,"Segoe UI",sans-serif;font-size:12px}.app{max-width:520px;margin:0 auto;padding:10px}.top{display:flex;align-items:center;justify-content:space-between;margin-bottom:8px}.brand{font-weight:800;font-size:16px}.pill{border:1px solid #111;background:#ffd900;border-radius:3px;padding:3px 6px;font-size:11px}.panel{background:#fff;border:2px solid #111;border-radius:6px;box-shadow:3px 3px 0 #111;margin-bottom:10px;padding:9px}.row{display:flex;gap:8px;align-items:center;flex-wrap:wrap}.muted{color:#555}.btn{border:2px solid #111;background:#ff3b30;color:#fff;border-radius:5px;padding:8px 10px;font-weight:800;font-size:12px;box-shadow:2px 2px 0 #111}.btn.secondary{background:#fff;color:#111}.btn.yellow{background:#ffd900;color:#111}.btn.danger{background:#111;color:#fff}.btn.icon{width:32px;height:32px;border-radius:50%;padding:0;font-size:18px;line-height:1}.btn:disabled{opacity:.45}.file{position:absolute;left:-9999px}.radio{display:inline-flex;gap:5px;align-items:center;border:1px solid #111;border-radius:4px;padding:5px 7px;background:#fafafa}.radio input{margin:0}.preview{width:100%;aspect-ratio:4/3;border:2px solid #111;background:#fff;image-rendering:pixelated;margin-top:8px}.grid{display:grid;grid-template-columns:repeat(2,minmax(0,1fr));gap:8px}.card{border:2px solid #111;border-radius:5px;background:#fff;overflow:hidden;position:relative}.thumb{width:100%;aspect-ratio:4/3;background:#f8f8f8;display:block;image-rendering:pixelated}.meta{padding:6px}.title{font-weight:800;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}.body{font-size:11px;color:#444;line-height:1.35;height:30px;overflow:hidden}.check{position:absolute;top:5px;left:5px;width:20px;height:20px}.tag{position:absolute;top:5px;right:5px;background:#ffd900;border:1px solid #111;border-radius:3px;padding:2px 4px;font-size:10px}.bar{display:flex;align-items:center;justify-content:space-between;gap:6px;margin:8px 0}.status{min-height:18px;color:#333}.note{border:2px solid #111;background:#fffbe6;border-radius:6px;padding:9px;margin-bottom:10px;box-shadow:3px 3px 0 #111}.note ul{margin:6px 0 0 18px;padding:0;line-height:1.55}.modal{position:fixed;inset:0;background:rgba(0,0,0,.45);display:none;align-items:center;justify-content:center;padding:12px}.modal.open{display:flex}.dialog{max-width:520px;width:100%;background:#fff;border:2px solid #111;border-radius:7px;box-shadow:4px 4px 0 #111;position:relative;padding:10px}.close{position:absolute;right:8px;top:8px;border:2px solid #111;background:#fff;border-radius:50%;width:28px;height:28px;font-weight:900}.big{width:100%;aspect-ratio:4/3;border:2px solid #111;image-rendering:pixelated}.empty{padding:18px;text-align:center;border:1px dashed #999;background:#fafafa}.split{display:grid;grid-template-columns:1fr;gap:8px}@media(min-width:460px){.split{grid-template-columns:190px 1fr}.grid{grid-template-columns:repeat(3,minmax(0,1fr))}}
</style></head><body><script src="/nav.js"></script><main class="app">
<div class="top"><div><div class="brand">InkScreen Transfer</div><div class="muted" id="endpoint">Loading address...</div></div><div class="row"><button class="btn secondary" id="settingsBtn">Settings</button><button class="btn secondary icon" id="helpBtn">!</button><div class="pill">400x300</div></div></div>
<section class="note" id="helpPanel" style="display:none"><b>How it works</b><ul><li>Upload 1 BP black/white or 2 BP four-color images; saved photos appear in the device gallery.</li><li>Slideshow off: the full-screen photo stays fixed. On: the device cycles photos at the chosen interval.</li><li>When the LAN service is on, the device's local IP shows at the top; manage photos from any device on your network.</li><li>Stop service only stops this web page; Stop &amp; sleep also turns off WiFi and enters deep sleep — press BOOT to wake.</li><li>Max battery: pick a photo, turn slideshow off, then Stop &amp; sleep — the e-paper keeps the last image.</li></ul></section>
<section class="panel split"><div><div class="title">Send Image</div><p class="muted">Choose an image, preview the conversion, then send it to the device.</p><div class="row"><label class="radio"><input name="fmt" type="radio" value="1bpp" checked>1 BP B/W</label><label class="radio"><input name="fmt" type="radio" value="bwry2bpp">2 BP 4-color</label></div><div class="row" style="margin-top:8px"><button class="btn yellow" id="pick">Choose image</button><button class="btn" id="send" disabled>Send</button></div><input class="file" id="file" type="file" accept="image/*"><div class="status" id="status">No image selected</div></div><div><canvas class="preview" id="preview" width="400" height="300"></canvas></div></section>
<section class="panel" id="settingsPanel" style="display:none"><div class="bar"><b>Slideshow interval</b><span class="muted" id="settingsState"></span></div><div class="row"><label class="radio"><input name="slide" type="radio" value="0">Off</label><label class="radio"><input name="slide" type="radio" value="5">5min</label><label class="radio"><input name="slide" type="radio" value="10">10min</label><label class="radio"><input name="slide" type="radio" value="30">30min</label><button class="btn yellow" id="saveSettings">Save</button><button class="btn secondary" id="stopService">Stop service</button><button class="btn danger" id="sleepNow">Stop & sleep</button></div></section>
<section class="panel"><div class="bar"><div><b>Device photos</b> <span class="muted" id="count"></span></div><div class="row"><button class="btn secondary" id="reload">Reload</button><button class="btn danger" id="batch" disabled>Delete selected</button></div></div><div id="photos" class="grid"><div class="empty">Loading...</div></div></section>
</main>
<div class="modal" id="modal"><div class="dialog"><button class="close" id="close">×</button><canvas class="big" id="big" width="400" height="300"></canvas><div class="meta"><input id="mTitle" style="width:100%;padding:7px;border:1px solid #111;font-weight:800"><div class="row" style="margin-top:6px"><input id="mDate" placeholder="Date" style="flex:1;padding:7px;border:1px solid #111"><input id="mLocation" placeholder="Place" style="flex:1;padding:7px;border:1px solid #111"></div><textarea id="mBody" rows="3" style="width:100%;margin-top:6px;padding:7px;border:1px solid #111"></textarea><div class="muted" id="mMeta" style="margin-top:5px"></div><div class="row" style="margin-top:8px"><button class="btn yellow" id="mSave">Save info</button><button class="btn secondary" id="mUp">Move up</button><button class="btn secondary" id="mDown">Move down</button><button class="btn danger" id="mDelete">Delete this</button></div></div></div></div>
<script>
const W=400,H=300,photosEl=document.getElementById('photos'),statusEl=document.getElementById('status'),pv=document.getElementById('preview'),fileEl=document.getElementById('file'),sendBtn=document.getElementById('send'),batchBtn=document.getElementById('batch'),countEl=document.getElementById('count'),settingsPanel=document.getElementById('settingsPanel'),settingsState=document.getElementById('settingsState'),endpointEl=document.getElementById('endpoint');let pending=null,pendingFmt='1bpp',items=[],selected=new Set(),active=null;
async function loadStatus(){try{const j=await (await fetch('/status')).json();endpointEl.textContent=`${j.mode==='lan'?'LAN':'InkScreen-AP'} / ${j.ip}`;document.title=`InkScreen Transfer ${j.ip}`}catch(e){endpointEl.textContent='Failed to load address'}}
function fmt(){return document.querySelector('input[name=fmt]:checked').value}
function rgba(c){return c===0?[0,0,0]:c===1?[255,255,255]:c===2?[255,217,0]:[220,0,0]}
function draw1(buf,canvas){const ctx=canvas.getContext('2d'),img=ctx.createImageData(W,H),d=img.data;for(let p=0,i=0;p<W*H;p++,i+=4){const v=(buf[p>>3]&(1<<(7-(p&7))))?255:0;d[i]=d[i+1]=d[i+2]=v;d[i+3]=255}ctx.putImageData(img,0,0)}
function draw2(buf,canvas){const ctx=canvas.getContext('2d'),img=ctx.createImageData(W,H),d=img.data;for(let p=0,i=0;p<W*H;p++,i+=4){const b=buf[p>>2],c=(b>>(6-((p&3)*2)))&3,r=rgba(c);d[i]=r[0];d[i+1]=r[1];d[i+2]=r[2];d[i+3]=255}ctx.putImageData(img,0,0)}
function fitImage(file){return new Promise((res,rej)=>{const img=new Image();img.onload=()=>{const c=document.createElement('canvas');c.width=W;c.height=H;const x=c.getContext('2d',{willReadFrequently:true});x.fillStyle='#fff';x.fillRect(0,0,W,H);const s=Math.min(W/img.width,H/img.height),w=Math.round(img.width*s),h=Math.round(img.height*s);x.drawImage(img,(W-w)/2,(H-h)/2,w,h);URL.revokeObjectURL(img.src);res(x.getImageData(0,0,W,H).data)};img.onerror=rej;img.src=URL.createObjectURL(file)})}
async function convert(file){const data=await fitImage(file),mode=fmt();pendingFmt=mode;if(mode==='bwry2bpp'){const work=new Array(H);for(let y=0;y<H;y++){work[y]=new Array(W);for(let x=0;x<W;x++){const i=(y*W+x)*4;work[y][x]={r:data[i],g:data[i+1],b:data[i+2]}}}const pal=[[0,0,0],[255,255,255],[255,0,0],[255,255,0]];const out=new Uint8Array(30000);for(let y=0;y<H;y++)for(let x=0;x<W;x++){const old=work[y][x];let minD=1e9,cIdx=0,cRgb=pal[0];for(let k=0;k<4;k++){const d=0.299*(old.r-pal[k][0])**2+0.587*(old.g-pal[k][1])**2+0.114*(old.b-pal[k][2])**2;if(d<minD){minD=d;cIdx=k;cRgb=pal[k]}}const bwry=cIdx===0?0:cIdx===1?1:cIdx===2?3:2;out[(y*W+x)>>2]|=bwry<<(6-((y*W+x)&3)*2);const eR=old.r-cRgb[0],eG=old.g-cRgb[1],eB=old.b-cRgb[2];const dist=(dy,dx,f)=>{const ny=y+dy,nx=x+dx;if(ny>=0&&ny<H&&nx>=0&&nx<W){work[ny][nx].r+=eR*f;work[ny][nx].g+=eG*f;work[ny][nx].b+=eB*f}};dist(0,1,7/16);dist(1,-1,3/16);dist(1,0,5/16);dist(1,1,1/16)}draw2(out,pv);return out}const gray=new Int16Array(W*H);for(let p=0,i=0;p<gray.length;p++,i+=4)gray[p]=(data[i]*30+data[i+1]*59+data[i+2]*11)/100|0;const out=new Uint8Array(15000);for(let y=0;y<H;y++)for(let x=0;x<W;x++){const p=y*W+x,old=Math.max(0,Math.min(255,gray[p])),nw=old>128?255:0,err=old-nw;if(nw>128)out[p>>3]|=1<<(7-(p&7));if(x+1<W)gray[p+1]+=err*7/16;if(y+1<H){if(x>0)gray[p+W-1]+=err*3/16;gray[p+W]+=err*5/16;if(x+1<W)gray[p+W+1]+=err/16}}draw1(out,pv);return out}
document.getElementById('pick').onclick=()=>fileEl.click();fileEl.onchange=async()=>{const f=fileEl.files[0];if(!f)return;statusEl.textContent='Converting...';try{pending=await convert(f);sendBtn.disabled=false;statusEl.textContent=`Preview ready: ${pendingFmt==='bwry2bpp'?'2 BP 4-color':'1 BP B/W'} — press Send to upload`}catch(e){statusEl.textContent='Image processing failed';sendBtn.disabled=true}};document.querySelectorAll('input[name=fmt]').forEach(r=>r.onchange=()=>{if(fileEl.files[0])fileEl.onchange()});
sendBtn.onclick=async()=>{if(!pending)return;sendBtn.disabled=true;statusEl.textContent='Uploading...';try{const r=await fetch('/upload?format='+encodeURIComponent(pendingFmt),{method:'POST',headers:{'Content-Type':'application/octet-stream'},body:pending});const j=await r.json();statusEl.textContent=j.success?'Sent and saved':'Failed: '+(j.error||'unknown');await loadPhotos()}catch(e){statusEl.textContent='Network error'}sendBtn.disabled=false};
async function loadBin(p,c){const b=new Uint8Array(await (await fetch('/photo?id='+encodeURIComponent(p.id),{cache:'no-store'})).arrayBuffer());(p.format==='bwry2bpp'||p.size>15000?draw2:draw1)(b,c)}
function updateBatch(){batchBtn.disabled=selected.size===0}
async function loadPhotos(){selected.clear();updateBatch();try{const j=await (await fetch('/photos',{cache:'no-store'})).json();items=j.photos||[];countEl.textContent=`${items.length} photos`;photosEl.innerHTML=items.length?'':'<div class="empty">No photos</div>';const thumbs=[];for(const p of items){const card=document.createElement('div');card.className='card';card.innerHTML=`<input class="check" type="checkbox"><span class="tag">${p.format==='bwry2bpp'?'2BP':'1BP'}</span><canvas class="thumb" width="400" height="300"></canvas><div class="meta"><div class="title">${p.title||p.id}</div><div class="body">${p.body||''}</div><div class="muted">${p.date||''} ${p.location||''}</div><div class="row" style="margin-top:5px"><button class="btn yellow show">Show</button><button class="btn secondary up">Move up</button><button class="btn secondary down">Move down</button></div></div>`;const c=card.querySelector('canvas'),ck=card.querySelector('input');ck.onclick=e=>{e.stopPropagation();ck.checked?selected.add(p.id):selected.delete(p.id);updateBatch()};card.querySelector('.show').onclick=e=>{e.stopPropagation();showPhoto(p.id)};card.querySelector('.up').onclick=e=>{e.stopPropagation();movePhoto(p.id,-1)};card.querySelector('.down').onclick=e=>{e.stopPropagation();movePhoto(p.id,1)};card.onclick=()=>openModal(p);photosEl.appendChild(card);thumbs.push([p,c])}for(const [p,c] of thumbs){await loadBin(p,c).catch(()=>{})}}catch(e){photosEl.innerHTML='<div class="empty">Load failed</div>'}}
function openModal(p){active=p;document.getElementById('modal').classList.add('open');document.getElementById('mTitle').value=p.title||'';document.getElementById('mDate').value=p.date||'';document.getElementById('mLocation').value=p.location||'';document.getElementById('mMeta').textContent=`${p.format==='bwry2bpp'?'2 BP 4-color':'1 BP B/W'} · ${p.width}x${p.height}`;document.getElementById('mBody').value=p.body||'';loadBin(p,document.getElementById('big')).catch(()=>{})}
document.getElementById('close').onclick=()=>document.getElementById('modal').classList.remove('open');document.getElementById('modal').onclick=e=>{if(e.target.id==='modal')document.getElementById('modal').classList.remove('open')};
async function delOne(id){return fetch('/photo?id='+encodeURIComponent(id),{method:'DELETE'}).then(r=>r.json())}
document.getElementById('mDelete').onclick=async()=>{if(!active)return;if(!confirm('Delete this photo?'))return;await delOne(active.id);document.getElementById('modal').classList.remove('open');loadPhotos()};
async function movePhoto(id,delta){await fetch('/photos/move',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({id,delta})});await loadPhotos()}
async function showPhoto(id){const j=await (await fetch('/photo/show',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({id})})).json();statusEl.textContent=j.success?'Now showing on device':'Show failed'}
document.getElementById('mUp').onclick=()=>active&&movePhoto(active.id,-1);
document.getElementById('mDown').onclick=()=>active&&movePhoto(active.id,1);
document.getElementById('mSave').onclick=async()=>{if(!active)return;const body={id:active.id,title:document.getElementById('mTitle').value,date:document.getElementById('mDate').value,location:document.getElementById('mLocation').value,body:document.getElementById('mBody').value};const r=await fetch('/photo/meta',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify(body)});if((await r.json()).success){document.getElementById('modal').classList.remove('open');await loadPhotos()}};
document.getElementById('settingsBtn').onclick=()=>{settingsPanel.style.display=settingsPanel.style.display==='none'?'block':'none';loadSettings()};
document.getElementById('helpBtn').onclick=()=>{const p=document.getElementById('helpPanel');p.style.display=p.style.display==='none'?'block':'none'};
async function loadSettings(){try{const j=await (await fetch('/settings')).json();document.querySelectorAll('input[name=slide]').forEach(r=>r.checked=Number(r.value)===j.slideshow_interval);const slide=j.slideshow_interval?`Slideshow ${j.slideshow_interval}min`:'Slideshow off';const svc=j.service_running?`Service on ${j.url||''}`:'Service stopping';settingsState.textContent=`${slide} · ${svc}`}catch(e){settingsState.textContent='Load failed'}}
document.getElementById('saveSettings').onclick=async()=>{const v=Number(document.querySelector('input[name=slide]:checked')?.value||0);const j=await (await fetch('/settings',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({slideshow_interval:v})})).json();settingsState.textContent=j.success?(v?`Saved ${v}min`:'Off'):'Save failed'};
document.getElementById('stopService').onclick=async()=>{if(!confirm('Stop the local transfer service?'))return;await fetch('/settings',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({service_enabled:false})});settingsState.textContent='Service stopping...'};
document.getElementById('sleepNow').onclick=async()=>{if(!confirm('Stop service and WiFi, then sleep?'))return;await fetch('/settings',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({service_enabled:false,wifi_enabled:false,sleep:true})});settingsState.textContent='Entering power-saving mode'};
batchBtn.onclick=async()=>{const ids=[...selected];if(!ids.length)return;if(!confirm(`Delete ${ids.length} photos?`))return;for(const id of ids)await delOne(id);loadPhotos()};document.getElementById('reload').onclick=loadPhotos;loadStatus();loadSettings();loadPhotos();
</script></body></html>
)HTML";

// The MakePlans pairing page and /api/makeplans handlers moved to
// widgets/makeplans/makeplans_http.cc; widgets register their own endpoints
// via widgets::RegisterHttpHandlers() below.

using web::CloseCurrentSession;
using web::ReadJsonBody;
using web::SendJson;

void CopyJsonString(cJSON* root, const char* key, char* out, size_t out_size) {
    if (!root || !key || !out || out_size == 0) return;
    cJSON* item = cJSON_GetObjectItemCaseSensitive(root, key);
    if (cJSON_IsString(item) && item->valuestring) {
        strlcpy(out, item->valuestring, out_size);
    }
}

struct DeferredControlRequest {
    ApTransferServer* server = nullptr;
    bool stop_wifi = false;
    bool enter_sleep = false;
};

void DeferredControlTask(void* arg) {
    auto* request = static_cast<DeferredControlRequest*>(arg);
    if (!request) {
        vTaskDelete(nullptr);
        return;
    }

    vTaskDelay(pdMS_TO_TICKS(300));
    if (request->server) {
        request->server->Stop();
    }
    if (request->stop_wifi || request->enter_sleep) {
        ESP_LOGI(kTag, "Stopping WiFi after web control request");
        esp_wifi_disconnect();
        esp_wifi_stop();
    }
    if (request->enter_sleep) {
        ESP_LOGI(kTag, "Entering deep sleep after web control request");
        esp_sleep_enable_ext0_wakeup(static_cast<gpio_num_t>(BOOT_BUTTON_GPIO), 0);
        esp_deep_sleep_start();
    }
    delete request;
    vTaskDelete(nullptr);
}

void ScheduleDeferredControl(ApTransferServer* server, bool stop_wifi, bool enter_sleep) {
    auto* request = new (std::nothrow) DeferredControlRequest{};
    if (!request) {
        ESP_LOGE(kTag, "Failed to allocate deferred control request");
        return;
    }
    request->server = server;
    request->stop_wifi = stop_wifi;
    request->enter_sleep = enter_sleep;
    BaseType_t ok = xTaskCreate(&DeferredControlTask,
                                "ap_web_control",
                                4096,
                                request,
                                4,
                                nullptr);
    if (ok != pdPASS) {
        ESP_LOGE(kTag, "Failed to create deferred control task");
        delete request;
    }
}

}  // namespace

ApTransferServer::ApTransferServer() {
    ESP_LOGI(kTag, "ApTransferServer created");
}

ApTransferServer::~ApTransferServer() {
    Stop();
    ESP_LOGI(kTag, "ApTransferServer destroyed");
}

void ApTransferServer::Start() {
    if (running_ || starting_) {
        ESP_LOGW(kTag, "Server already running");
        return;
    }

    ESP_LOGI(kTag, "Starting AP Transfer Server async");
    mode_ = TransferMode::kAp;
    starting_ = true;
    BaseType_t ok = xTaskCreate(&ApTransferServer::StartTask,
                                "ap_transfer_start",
                                16384,
                                this,
                                5,
                                &start_task_);
    if (ok != pdPASS) {
        starting_ = false;
        start_task_ = nullptr;
        mode_ = TransferMode::kNone;
        ESP_LOGE(kTag, "Failed to create AP start task");
        NotifyState(kError, "Start task failed");
    }
}

bool ApTransferServer::StartLan(const std::string& ip_address) {
    if (running_ || starting_) {
        ESP_LOGW(kTag, "Server already running");
        return true;
    }
    if (ip_address.empty()) {
        ESP_LOGW(kTag, "LAN HTTP server start skipped: empty IP address");
        NotifyState(kError, "No WiFi IP");
        return false;
    }

    mode_ = TransferMode::kLan;
    ap_ip_ = ip_address;
    ESP_LOGI(kTag, "Starting LAN HTTP server at http://%s/", ap_ip_.c_str());
    if (!StartHttpServer()) {
        running_ = false;
        mode_ = TransferMode::kNone;
        NotifyState(kError, "HTTP start failed");
        return false;
    }
    running_ = true;
    NotifyState(kApStarted, ap_ip_);
    return true;
}

void ApTransferServer::StartTask(void* arg) {
    auto* self = static_cast<ApTransferServer*>(arg);
    if (!self) {
        vTaskDelete(nullptr);
        return;
    }

    ESP_LOGI(kTag, "AP start task running, stack watermark=%u",
             static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)));
    vTaskDelay(pdMS_TO_TICKS(100));

    if (!self->starting_) {
        ESP_LOGI(kTag, "AP start task cancelled before WiFi init");
        self->start_task_ = nullptr;
        vTaskDelete(nullptr);
        return;
    }

    if (!self->StartAccessPoint()) {
        self->running_ = false;
        self->starting_ = false;
        self->start_task_ = nullptr;
        self->mode_ = TransferMode::kNone;
        self->NotifyState(kError, "AP start failed");
        vTaskDelete(nullptr);
        return;
    }
    if (!self->starting_) {
        ESP_LOGI(kTag, "AP start task cancelled after WiFi init");
        self->start_task_ = nullptr;
        vTaskDelete(nullptr);
        return;
    }

    if (!self->StartHttpServer()) {
        self->running_ = false;
        self->starting_ = false;
        self->start_task_ = nullptr;
        self->mode_ = TransferMode::kNone;
        self->NotifyState(kError, "HTTP start failed");
        vTaskDelete(nullptr);
        return;
    }

    self->running_ = true;
    self->starting_ = false;
    self->start_task_ = nullptr;
    self->NotifyState(kApStarted, self->GetApIp());
    ESP_LOGI(kTag, "AP start task done, stack watermark=%u",
             static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)));
    vTaskDelete(nullptr);
}

void ApTransferServer::Stop() {
    if (!running_ && !starting_ && server_ == nullptr && ap_netif_ == nullptr) return;

    ESP_LOGI(kTag, "Stopping AP Transfer Server");
    const TransferMode old_mode = mode_;
    starting_ = false;
    start_task_ = nullptr;

    if (server_) {
        httpd_stop(server_);
        server_ = nullptr;
    }

    if (old_mode == TransferMode::kAp) {
        ESP_LOGI(kTag, "Returning WiFi to STA mode");
        esp_err_t err = esp_wifi_set_mode(WIFI_MODE_STA);
        if (err != ESP_OK) {
            ESP_LOGW(kTag, "esp_wifi_set_mode(STA) failed: %s", esp_err_to_name(err));
        }
        err = esp_wifi_connect();
        if (err != ESP_OK && err != ESP_ERR_WIFI_CONN) {
            ESP_LOGW(kTag, "esp_wifi_connect failed after AP stop: %s", esp_err_to_name(err));
        }

        WifiManager::GetInstance().ResumeStationAfterExternalAp();
    }

    if (ap_netif_) {
        esp_netif_destroy_default_wifi(ap_netif_);
        ap_netif_ = nullptr;
    }

    running_ = false;
    mode_ = TransferMode::kNone;
    NotifyState(kStopped, "Server stopped");

}

bool ApTransferServer::StartAccessPoint() {
    WifiManager::GetInstance().SuspendStationForExternalAp();

    // AP mode is entered from several states: normal STA, user-disabled WiFi,
    // and after long idle/sleep. Stop any stale WiFi activity first so the AP
    // beacon is backed by a fresh driver state instead of a half-suspended STA.
    esp_err_t err = esp_wifi_scan_stop();
    if (err != ESP_OK && err != ESP_ERR_WIFI_NOT_STARTED && err != ESP_ERR_WIFI_STATE) {
        ESP_LOGW(kTag, "esp_wifi_scan_stop before AP failed: %s", esp_err_to_name(err));
    }
    err = esp_wifi_disconnect();
    if (err != ESP_OK && err != ESP_ERR_WIFI_NOT_STARTED && err != ESP_ERR_WIFI_CONN) {
        ESP_LOGW(kTag, "esp_wifi_disconnect before AP failed: %s", esp_err_to_name(err));
    }
    err = esp_wifi_stop();
    if (err != ESP_OK && err != ESP_ERR_WIFI_NOT_STARTED) {
        ESP_LOGW(kTag, "esp_wifi_stop before AP failed: %s", esp_err_to_name(err));
    }
    vTaskDelay(pdMS_TO_TICKS(120));

    if (ap_netif_) {
        esp_netif_destroy_default_wifi(ap_netif_);
        ap_netif_ = nullptr;
    }

    // Create AP netif
    if (!ap_netif_) {
        ap_netif_ = esp_netif_create_default_wifi_ap();
    }
    if (!ap_netif_) {
        ESP_LOGE(kTag, "Failed to create AP netif");
        return false;
    }

    // Configure IP: 192.168.4.1
    esp_netif_ip_info_t ip_info;
    IP4_ADDR(&ip_info.ip, 192, 168, 4, 1);
    IP4_ADDR(&ip_info.gw, 192, 168, 4, 1);
    IP4_ADDR(&ip_info.netmask, 255, 255, 255, 0);

    err = esp_netif_dhcps_stop(ap_netif_);
    if (err != ESP_OK) {
        ESP_LOGW(kTag, "esp_netif_dhcps_stop failed: %s", esp_err_to_name(err));
    }
    err = esp_netif_set_ip_info(ap_netif_, &ip_info);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "esp_netif_set_ip_info failed: %s", esp_err_to_name(err));
        return false;
    }
    err = esp_netif_dhcps_start(ap_netif_);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "esp_netif_dhcps_start failed: %s", esp_err_to_name(err));
        return false;
    }

    // WiFi AP config
    wifi_config_t wifi_config = {};
    strcpy((char*)wifi_config.ap.ssid, kApSsid);
    wifi_config.ap.ssid_len = strlen(kApSsid);
    wifi_config.ap.max_connection = 4;
    wifi_config.ap.channel = 1;
    strcpy((char*)wifi_config.ap.password, kApPassword);
    wifi_config.ap.authmode = WIFI_AUTH_WPA2_PSK;

    ESP_LOGI(kTag, "Setting WiFi AP mode");
    err = esp_wifi_set_mode(WIFI_MODE_AP);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "esp_wifi_set_mode(AP) failed: %s", esp_err_to_name(err));
        return false;
    }
    ESP_LOGI(kTag, "Setting WiFi AP config");
    err = esp_wifi_set_config(WIFI_IF_AP, &wifi_config);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "esp_wifi_set_config(AP) failed: %s", esp_err_to_name(err));
        return false;
    }
    err = esp_wifi_set_ps(WIFI_PS_NONE);
    if (err != ESP_OK) {
        ESP_LOGW(kTag, "esp_wifi_set_ps(NONE) failed: %s", esp_err_to_name(err));
    }
    esp_err_t start_err = esp_wifi_start();
    if (start_err != ESP_OK) {
        ESP_LOGE(kTag, "esp_wifi_start failed: %s", esp_err_to_name(start_err));
        return false;
    }

    // Keep the AP IP fixed and log the same address that the screen renders.
    // This avoids confusing users with any transient netif readback while Wi-Fi
    // mode is switching.
    ap_ip_ = kApIp;

    ESP_LOGI(kTag, "AP started: SSID=%s, IP=%s", kApSsid, ap_ip_.c_str());
    return true;
}

bool ApTransferServer::StartHttpServer() {
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    // Core handlers below + every widget's declared handler count, with
    // headroom. Undersizing silently drops registrations (a /photo/show
    // handler once vanished this way), so this is computed, not guessed.
    config.max_uri_handlers = kCoreUriHandlerCount + widgets::HttpHandlerCount() + 2;
    config.max_open_sockets = 4;
    config.recv_wait_timeout = 30;  // Large images take time
    config.send_wait_timeout = 10;
    config.lru_purge_enable = true;
    
    esp_err_t err = httpd_start(&server_, &config);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "Failed to start HTTP server: %s", esp_err_to_name(err));
        server_ = nullptr;
        return false;
    }

    // Register handlers
    httpd_uri_t index_uri = {
        .uri = "/",
        .method = HTTP_GET,
        .handler = OverviewHandler,
        .user_ctx = this
    };
    if (httpd_register_uri_handler(server_, &index_uri) != ESP_OK) return false;

    httpd_uri_t gallery_uri = {
        .uri = "/gallery",
        .method = HTTP_GET,
        .handler = GalleryHandler,
        .user_ctx = this
    };
    if (httpd_register_uri_handler(server_, &gallery_uri) != ESP_OK) return false;

    httpd_uri_t nav_uri = {
        .uri = "/nav.js",
        .method = HTTP_GET,
        .handler = NavJsHandler,
        .user_ctx = this
    };
    if (httpd_register_uri_handler(server_, &nav_uri) != ESP_OK) return false;

    httpd_uri_t upload_uri = {
        .uri = "/upload",
        .method = HTTP_POST,
        .handler = UploadHandler,
        .user_ctx = this
    };
    if (httpd_register_uri_handler(server_, &upload_uri) != ESP_OK) return false;

    httpd_uri_t status_uri = {
        .uri = "/status",
        .method = HTTP_GET,
        .handler = StatusHandler,
        .user_ctx = this
    };
    if (httpd_register_uri_handler(server_, &status_uri) != ESP_OK) return false;

    httpd_uri_t settings_get_uri = {
        .uri = "/settings",
        .method = HTTP_GET,
        .handler = SettingsHandler,
        .user_ctx = this
    };
    if (httpd_register_uri_handler(server_, &settings_get_uri) != ESP_OK) return false;

    httpd_uri_t settings_post_uri = {
        .uri = "/settings",
        .method = HTTP_POST,
        .handler = SettingsHandler,
        .user_ctx = this
    };
    if (httpd_register_uri_handler(server_, &settings_post_uri) != ESP_OK) return false;

    httpd_uri_t pages_get_uri = {
        .uri = "/api/pages",
        .method = HTTP_GET,
        .handler = PagesConfigHandler,
        .user_ctx = this
    };
    if (httpd_register_uri_handler(server_, &pages_get_uri) != ESP_OK) return false;

    httpd_uri_t pages_post_uri = {
        .uri = "/api/pages",
        .method = HTTP_POST,
        .handler = PagesConfigHandler,
        .user_ctx = this
    };
    if (httpd_register_uri_handler(server_, &pages_post_uri) != ESP_OK) return false;

    httpd_uri_t photos_uri = {
        .uri = "/photos",
        .method = HTTP_GET,
        .handler = PhotosHandler,
        .user_ctx = this
    };
    if (httpd_register_uri_handler(server_, &photos_uri) != ESP_OK) return false;

    httpd_uri_t photo_get_uri = {
        .uri = "/photo",
        .method = HTTP_GET,
        .handler = PhotoHandler,
        .user_ctx = this
    };
    if (httpd_register_uri_handler(server_, &photo_get_uri) != ESP_OK) return false;

    httpd_uri_t photo_delete_uri = {
        .uri = "/photo",
        .method = HTTP_DELETE,
        .handler = PhotoHandler,
        .user_ctx = this
    };
    if (httpd_register_uri_handler(server_, &photo_delete_uri) != ESP_OK) return false;

    httpd_uri_t photo_meta_uri = {
        .uri = "/photo/meta",
        .method = HTTP_POST,
        .handler = PhotoMetaHandler,
        .user_ctx = this
    };
    if (httpd_register_uri_handler(server_, &photo_meta_uri) != ESP_OK) return false;

    httpd_uri_t photo_move_uri = {
        .uri = "/photos/move",
        .method = HTTP_POST,
        .handler = PhotoMoveHandler,
        .user_ctx = this
    };
    if (httpd_register_uri_handler(server_, &photo_move_uri) != ESP_OK) return false;

    httpd_uri_t photo_show_uri = {
        .uri = "/photo/show",
        .method = HTTP_POST,
        .handler = PhotoShowHandler,
        .user_ctx = this
    };
    if (httpd_register_uri_handler(server_, &photo_show_uri) != ESP_OK) return false;

    httpd_uri_t device_page_uri = {
        .uri = "/device",
        .method = HTTP_GET,
        .handler = DevicePageHandler,
        .user_ctx = this
    };
    if (httpd_register_uri_handler(server_, &device_page_uri) != ESP_OK) return false;

    httpd_uri_t device_api_uri = {
        .uri = "/api/device",
        .method = HTTP_GET,
        .handler = DeviceStatusHandler,
        .user_ctx = this
    };
    if (httpd_register_uri_handler(server_, &device_api_uri) != ESP_OK) return false;

    if (!widgets::RegisterHttpHandlers(server_)) {
        ESP_LOGE(kTag, "Widget HTTP handler registration failed");
        return false;
    }

    ESP_LOGI(kTag, "HTTP server started at http://%s/", ap_ip_.c_str());
    return true;
}

esp_err_t ApTransferServer::OverviewHandler(httpd_req_t* req) {
    httpd_resp_set_type(req, "text/html");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "Connection", "close");
    esp_err_t ret = httpd_resp_send(req, kOverviewHtml, strlen(kOverviewHtml));
    CloseCurrentSession(req);
    return ret;
}

esp_err_t ApTransferServer::NavJsHandler(httpd_req_t* req) {
    // Menu order: Overview, the web pages of the device's enabled pages in
    // their Apps-menu order, the remaining web pages, Device. Titles and
    // summaries are compile-time constants, so no JSON escaping is needed.
    struct Link { const char* path; const char* title; const char* summary; };
    std::vector<Link> links = {{"/", "Overview", ""}};
    auto add = [&links](const Link& link) {
        for (const auto& l : links) {
            if (strcmp(l.path, link.path) == 0) return;
        }
        links.push_back(link);
    };
    const Link gallery = {"/gallery", "Gallery",
                          "Send photos, manage the gallery and slideshow, stop or sleep"};
    const std::vector<ui::RawDrawPageId> enabled = ui::pageconfig::EnabledPages();
    for (ui::RawDrawPageId page : enabled) {
        if (page == ui::RawDrawPageId::Gallery) {
            add(gallery);
        } else if (const widgets::WidgetDef* def = widgets::FindWidget(page)) {
            if (def->web_path) add({def->web_path, def->web_title, def->web_summary});
        }
    }
    add(gallery);
    for (const auto& def : widgets::All()) {
        if (def.web_path) add({def.web_path, def.web_title, def.web_summary});
    }
    add({"/device", "Device", "Power, battery-run log, WiFi, memory and firmware"});

    std::string js = "window.SG_LINKS=[";
    for (size_t i = 0; i < links.size(); ++i) {
        if (i > 0) js += ",";
        js += "{\"path\":\"";
        js += links[i].path;
        js += "\",\"title\":\"";
        js += links[i].title;
        js += "\",\"summary\":\"";
        js += links[i].summary ? links[i].summary : "";
        js += "\"}";
    }
    // The device's own Apps menu and home page, by title, for the overview.
    js += "];window.SG_APPS=[";
    for (size_t i = 0; i < enabled.size(); ++i) {
        if (i > 0) js += ",";
        js += "\"";
        js += ui::RawDrawUiManager::GetPageTitle(enabled[i]);
        js += "\"";
    }
    js += "];window.SG_HOME=\"";
    js += ui::RawDrawUiManager::GetPageTitle(ui::pageconfig::HomePage());
    js += "\";";
    js += kNavJs;
    httpd_resp_set_type(req, "application/javascript");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "Connection", "close");
    esp_err_t ret = httpd_resp_send(req, js.c_str(), js.size());
    CloseCurrentSession(req);
    return ret;
}

esp_err_t ApTransferServer::GalleryHandler(httpd_req_t* req) {
    httpd_resp_set_type(req, "text/html");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "Connection", "close");
    esp_err_t ret = httpd_resp_send(req, kUploadHtml, strlen(kUploadHtml));
    CloseCurrentSession(req);
    return ret;
}

esp_err_t ApTransferServer::UploadHandler(httpd_req_t* req) {
    auto* self = static_cast<ApTransferServer*>(req->user_ctx);
    
    self->NotifyState(kReceivingImage, "Receiving image...");

    char query[96] = {};
    char format[16] = {};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        httpd_query_key_value(query, "format", format, sizeof(format));
    }
    const bool is_2bpp = strcmp(format, "bwry2bpp") == 0 || strcmp(format, "2bpp") == 0;
    const size_t expected_size = is_2bpp ? kImage2bppSize : kImage1bppSize;

    if (req->content_len != expected_size) {
        ESP_LOGW(kTag, "Invalid upload size: %u", static_cast<unsigned>(req->content_len));
        httpd_resp_set_type(req, "application/json");
        httpd_resp_set_hdr(req, "Connection", "close");
        esp_err_t send_ret = httpd_resp_send(req, is_2bpp
            ? "{\"success\":false,\"error\":\"Expected 400x300 2bpp 4-color data\"}"
            : "{\"success\":false,\"error\":\"Expected 400x300 1bpp data\"}",
            HTTPD_RESP_USE_STRLEN);
        CloseCurrentSession(req);
        return send_ret == ESP_OK ? ESP_FAIL : send_ret;
    }

    auto* buf = static_cast<uint8_t*>(malloc(expected_size));
    if (!buf) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "No memory");
        return ESP_FAIL;
    }

    size_t received = 0;
    while (received < expected_size) {
        int ret = httpd_req_recv(req, reinterpret_cast<char*>(buf + received),
                                 expected_size - received);
        if (ret <= 0) {
            free(buf);
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Receive failed");
            return ESP_FAIL;
        }
        received += static_cast<size_t>(ret);
    }

    ESP_LOGI(kTag, "Received %u bytes", static_cast<unsigned>(received));
    self->NotifyState(kProcessingImage, "Processing...");

    PhotoInfo info = {};
    const uint32_t now = static_cast<uint32_t>(time(nullptr));
    const uint64_t ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
    snprintf(info.id, sizeof(info.id), "ap%011llu",
             static_cast<unsigned long long>(ms % 100000000000ULL));
    snprintf(info.title, sizeof(info.title), is_2bpp ? "WiFi 4-color image" : "WiFi B/W image");
    snprintf(info.location, sizeof(info.location), "WiFi AP");
    snprintf(info.body, sizeof(info.body), is_2bpp ? "Image Transfer · 2 BP 4-color" : "Image Transfer · 1 BP B/W");
    info.width = kScreenWidth;
    info.height = kScreenHeight;
    info.file_size = expected_size;
    info.timestamp = now > 0 ? now : static_cast<uint32_t>(ms / 1000);

    if (now > 0) {
        time_t t = now;
        struct tm tm_info;
        localtime_r(&t, &tm_info);
        strftime(info.date, sizeof(info.date), "%Y-%m-%d", &tm_info);
    }

    const bool saved = photo_save(&info, buf) == 0;
    free(buf);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Connection", "close");
    if (saved) {
        self->NotifyState(kImageSaved, info.id);
        if (self->image_received_callback_) {
            self->image_received_callback_(info.id);
        }
        if (self->photos_changed_callback_) {
            self->photos_changed_callback_();
        }
        std::string response = std::string("{\"success\":true,\"id\":\"") + info.id + "\"}";
        esp_err_t send_ret = httpd_resp_send(req, response.c_str(), static_cast<ssize_t>(response.size()));
        if (send_ret != ESP_OK) {
            ESP_LOGW(kTag, "Upload response send failed: %s", esp_err_to_name(send_ret));
            return send_ret;
        }
        CloseCurrentSession(req);
        // Return the device screen to the connection/instructions page after a
        // successful upload. Keeping the renderer in kComplete left the panel
        // showing the saved file id and made the AP flow look stuck before the
        // next upload.
        self->NotifyState(kApStarted, self->GetApIp());
        return ESP_OK;
    }

    self->NotifyState(kError, "Save failed");
    esp_err_t send_ret = httpd_resp_send(req, "{\"success\":false,\"error\":\"Save failed\"}", HTTPD_RESP_USE_STRLEN);
    CloseCurrentSession(req);
    return send_ret == ESP_OK ? ESP_FAIL : send_ret;
}

esp_err_t ApTransferServer::StatusHandler(httpd_req_t* req) {
    auto* self = static_cast<ApTransferServer*>(req->user_ctx);
    const char* mode = "ap";
    const char* ip = kApIp;
    if (self != nullptr) {
        mode = self->mode_ == TransferMode::kLan ? "lan" : "ap";
        ip = self->ap_ip_.empty() ? kApIp : self->ap_ip_.c_str();
    }
    char response[128];
    snprintf(response, sizeof(response),
             "{\"status\":\"ready\",\"mode\":\"%s\",\"ip\":\"%s\",\"url\":\"http://%s/\"}",
             mode, ip, ip);
    SendJson(req, response);
    return ESP_OK;
}

esp_err_t ApTransferServer::DevicePageHandler(httpd_req_t* req) {
    httpd_resp_set_type(req, "text/html");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "Connection", "close");
    esp_err_t ret = httpd_resp_send(req, kDeviceHtml, strlen(kDeviceHtml));
    CloseCurrentSession(req);
    return ret;
}

// GET /api/device — live power/system readings plus the battery-run log.
esp_err_t ApTransferServer::DeviceStatusHandler(httpd_req_t* req) {
    auto& board = Board::GetInstance();
    int pct = -1;
    bool charging = false;
    bool discharging = false;
    board.GetBatteryLevel(pct, charging, discharging);
    const int mv = board.GetBatteryMillivolts();

    int rssi = 0;
    wifi_ap_record_t ap = {};
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        rssi = ap.rssi;
    }
    const time_t now = time(nullptr);

    std::string json = "{\"power\":\"";
    json += discharging ? "battery" : "usb";
    json += "\",\"charge\":\"";
    json += discharging ? "discharging" : (charging ? "charging" : "full");
    json += "\",\"battery_pct\":" + std::to_string(pct);
    json += ",\"battery_mv\":" + std::to_string(mv);
    json += ",\"uptime_s\":" + std::to_string(esp_timer_get_time() / 1000000);
    json += ",\"reset_reason\":\"";
    json += ResetReasonName(esp_reset_reason());
    json += "\",\"rssi\":" + std::to_string(rssi);
    json += ",\"heap_free\":" + std::to_string(esp_get_free_heap_size());
    json += ",\"time\":" + std::to_string(now >= 1700000000 ? static_cast<long long>(now) : 0LL);
    json += ",\"firmware\":\"";
    json += esp_app_get_description()->version;
    json += "\",\"run\":" + battery_stats::RunJson();
    json += ",\"success\":true}";
    SendJson(req, json.c_str());
    return ESP_OK;
}

// GET/POST /api/pages — device role configuration.
// GET returns {"home":..,"enabled":[..],"intervals":{..},"success":true}.
// POST accepts any of: {"home":"weather"}, {"enabled":["weather","gallery"]},
// {"intervals":{"weather":30}}. Home/enabled apply live (quick-switch rebuilds
// from NVS); interval changes take effect at the next boot/wake, when data
// source timers are armed.
esp_err_t ApTransferServer::PagesConfigHandler(httpd_req_t* req) {
    if (req->method == HTTP_POST) {
        cJSON* root = ReadJsonBody(req);
        if (!root) {
            SendJson(req, "{\"success\":false,\"error\":\"bad_json\"}");
            return ESP_FAIL;
        }
        bool ok = true;
        cJSON* home = cJSON_GetObjectItemCaseSensitive(root, "home");
        if (cJSON_IsString(home)) {
            ok = ui::pageconfig::SetHomePage(home->valuestring) && ok;
        }
        cJSON* enabled = cJSON_GetObjectItemCaseSensitive(root, "enabled");
        if (cJSON_IsArray(enabled)) {
            std::vector<std::string> names;
            cJSON* item = nullptr;
            cJSON_ArrayForEach(item, enabled) {
                if (cJSON_IsString(item)) names.push_back(item->valuestring);
            }
            ok = ui::pageconfig::SetEnabledPages(names) && ok;
        }
        cJSON* intervals = cJSON_GetObjectItemCaseSensitive(root, "intervals");
        if (cJSON_IsObject(intervals)) {
            Settings nvs("datasrc", true);
            cJSON* item = nullptr;
            cJSON_ArrayForEach(item, intervals) {
                if (cJSON_IsNumber(item) && item->string && item->valueint >= 0) {
                    nvs.SetInt(item->string, item->valueint);
                    ESP_LOGI(kTag, "Data source interval set: %s=%d min",
                             item->string, item->valueint);
                }
            }
            data_sources_reload();
        }
        cJSON_Delete(root);
        if (!ok) {
            SendJson(req, "{\"success\":false,\"error\":\"invalid_page\"}");
            return ESP_OK;
        }
    }

    std::string json = ui::pageconfig::ToJson();
    json.pop_back();  // reopen the object to splice in intervals
    json += ",\"intervals\":{";
    for (size_t i = 0; i < data_sources_count(); ++i) {
        const char* name = data_source_name(i);
        if (!name) continue;
        if (i > 0) json += ",";
        json += "\"";
        json += name;
        json += "\":";
        json += std::to_string(data_source_interval_minutes(name));
    }
    json += "},\"success\":true}";
    SendJson(req, json.c_str());
    return ESP_OK;
}

esp_err_t ApTransferServer::SettingsHandler(httpd_req_t* req) {
    auto* self = static_cast<ApTransferServer*>(req->user_ctx);
    Settings nvs(kGalleryNamespace, req->method == HTTP_POST);
    int interval = nvs.GetInt(kSlideshowIntervalKey, 5);
    bool close_service = false;
    bool stop_wifi = false;
    bool enter_sleep = false;

    if (req->method == HTTP_POST) {
        cJSON* root = ReadJsonBody(req);
        if (!root) {
            SendJson(req, "{\"success\":false,\"error\":\"bad_json\"}");
            return ESP_FAIL;
        }
        cJSON* item = cJSON_GetObjectItemCaseSensitive(root, "slideshow_interval");
        if (cJSON_IsNumber(item)) {
            interval = item->valueint;
            if (interval != 0 && interval != 5 && interval != 10 && interval != 30) {
                interval = 5;
            }
            nvs.SetInt(kSlideshowIntervalKey, interval);
            if (self && self->settings_changed_callback_) {
                self->settings_changed_callback_(interval);
            }
            ESP_LOGI(kTag, "AP settings updated: slideshow_interval=%d", interval);
        }
        cJSON* service_item = cJSON_GetObjectItemCaseSensitive(root, "service_enabled");
        if (cJSON_IsBool(service_item) && !cJSON_IsTrue(service_item)) {
            close_service = true;
        }
        cJSON* wifi_item = cJSON_GetObjectItemCaseSensitive(root, "wifi_enabled");
        if (cJSON_IsBool(wifi_item) && !cJSON_IsTrue(wifi_item)) {
            stop_wifi = true;
        }
        cJSON* sleep_item = cJSON_GetObjectItemCaseSensitive(root, "sleep");
        if (cJSON_IsBool(sleep_item) && cJSON_IsTrue(sleep_item)) {
            close_service = true;
            stop_wifi = true;
            enter_sleep = true;
        }
        cJSON_Delete(root);
    }

    const char* mode = "ap";
    const char* ip = kApIp;
    if (self != nullptr) {
        mode = self->mode_ == TransferMode::kLan ? "lan" : "ap";
        ip = self->ap_ip_.empty() ? kApIp : self->ap_ip_.c_str();
    }
    char response[256];
    snprintf(response, sizeof(response),
             "{\"success\":true,\"slideshow_interval\":%d,\"service_running\":%s,"
             "\"mode\":\"%s\",\"ip\":\"%s\",\"url\":\"http://%s/\","
             "\"closing\":%s,\"sleep\":%s}",
             interval,
             self && self->IsRunning() ? "true" : "false",
             mode,
             ip,
             ip,
             close_service ? "true" : "false",
             enter_sleep ? "true" : "false");
    SendJson(req, response);
    if (close_service || stop_wifi || enter_sleep) {
        ESP_LOGI(kTag, "Web control requested: close_service=%d stop_wifi=%d sleep=%d",
                 close_service ? 1 : 0,
                 stop_wifi ? 1 : 0,
                 enter_sleep ? 1 : 0);
        ScheduleDeferredControl(self, stop_wifi, enter_sleep);
    }
    return ESP_OK;
}

esp_err_t ApTransferServer::PhotosHandler(httpd_req_t* req) {
    cJSON* root = cJSON_CreateObject();
    cJSON* photos = cJSON_CreateArray();
    if (!root || !photos) {
        if (root) cJSON_Delete(root);
        if (photos) cJSON_Delete(photos);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "No memory");
        return ESP_FAIL;
    }
    cJSON_AddItemToObject(root, "photos", photos);

    const int count = photo_get_count();
    for (int i = 0; i < count && i < PHOTO_MAX_PHOTOS; ++i) {
        PhotoInfo info = {};
        if (photo_get_by_index(i, &info) != 0) continue;
        cJSON* item = cJSON_CreateObject();
        if (!item) continue;
        cJSON_AddStringToObject(item, "id", info.id);
        cJSON_AddStringToObject(item, "title", info.title);
        cJSON_AddStringToObject(item, "date", info.date);
        cJSON_AddStringToObject(item, "location", info.location);
        cJSON_AddStringToObject(item, "body", info.body);
        cJSON_AddNumberToObject(item, "width", info.width);
        cJSON_AddNumberToObject(item, "height", info.height);
        cJSON_AddNumberToObject(item, "size", info.file_size);
        cJSON_AddStringToObject(item, "format", info.file_size > kImage1bppSize ? "bwry2bpp" : "1bpp");
        cJSON_AddItemToArray(photos, item);
    }

    char* json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!json) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "No memory");
        return ESP_FAIL;
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Connection", "close");
    esp_err_t ret = httpd_resp_sendstr(req, json);
    CloseCurrentSession(req);
    cJSON_free(json);
    return ret;
}

esp_err_t ApTransferServer::PhotoHandler(httpd_req_t* req) {
    char query[64] = {};
    char id[16] = {};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
        httpd_query_key_value(query, "id", id, sizeof(id)) != ESP_OK ||
        id[0] == '\0') {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing id");
        return ESP_FAIL;
    }

    if (req->method == HTTP_DELETE) {
        const bool deleted = photo_delete(id) == 0;
        httpd_resp_set_type(req, "application/json");
        httpd_resp_set_hdr(req, "Connection", "close");
        esp_err_t ret = httpd_resp_send(req, deleted ? "{\"success\":true}" : "{\"success\":false}",
                                        HTTPD_RESP_USE_STRLEN);
        CloseCurrentSession(req);
        if (ret != ESP_OK) return ret;
        return deleted ? ESP_OK : ESP_FAIL;
    }

    PhotoInfo info = {};
    bool found = false;
    const int count = photo_get_count();
    for (int i = 0; i < count && i < PHOTO_MAX_PHOTOS; ++i) {
        if (photo_get_by_index(i, &info) == 0 && strcmp(info.id, id) == 0) {
            found = true;
            break;
        }
    }
    if (!found || info.file_size == 0 || info.file_size > kImage2bppSize) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Not found");
        return ESP_FAIL;
    }

    auto* buf = static_cast<uint8_t*>(malloc(info.file_size));
    if (!buf) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "No memory");
        return ESP_FAIL;
    }
    const int bytes = photo_load(id, buf, info.file_size);
    if (bytes <= 0) {
        free(buf);
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Not found");
        return ESP_FAIL;
    }
    httpd_resp_set_type(req, "application/octet-stream");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "Connection", "close");
    esp_err_t ret = httpd_resp_send(req, reinterpret_cast<const char*>(buf), bytes);
    CloseCurrentSession(req);
    free(buf);
    return ret;
}

esp_err_t ApTransferServer::PhotoMetaHandler(httpd_req_t* req) {
    cJSON* root = ReadJsonBody(req);
    if (!root) {
        SendJson(req, "{\"success\":false,\"error\":\"bad_json\"}");
        return ESP_FAIL;
    }

    char id[16] = {};
    CopyJsonString(root, "id", id, sizeof(id));
    PhotoInfo info = {};
    bool found = false;
    const int count = photo_get_count();
    for (int i = 0; i < count && i < PHOTO_MAX_PHOTOS; ++i) {
        if (photo_get_by_index(i, &info) == 0 && strcmp(info.id, id) == 0) {
            found = true;
            break;
        }
    }
    if (!found) {
        cJSON_Delete(root);
        SendJson(req, "{\"success\":false,\"error\":\"not_found\"}");
        return ESP_FAIL;
    }

    CopyJsonString(root, "title", info.title, sizeof(info.title));
    CopyJsonString(root, "date", info.date, sizeof(info.date));
    CopyJsonString(root, "location", info.location, sizeof(info.location));
    CopyJsonString(root, "body", info.body, sizeof(info.body));
    cJSON_Delete(root);

    auto* self = static_cast<ApTransferServer*>(req->user_ctx);
    const bool ok = photo_update_info(id, &info) == 0;
    if (ok && self && self->photos_changed_callback_) {
        self->photos_changed_callback_();
    }
    SendJson(req, ok ? "{\"success\":true}" : "{\"success\":false}");
    return ok ? ESP_OK : ESP_FAIL;
}

esp_err_t ApTransferServer::PhotoMoveHandler(httpd_req_t* req) {
    cJSON* root = ReadJsonBody(req);
    if (!root) {
        SendJson(req, "{\"success\":false,\"error\":\"bad_json\"}");
        return ESP_FAIL;
    }
    char id[16] = {};
    CopyJsonString(root, "id", id, sizeof(id));
    cJSON* delta_item = cJSON_GetObjectItemCaseSensitive(root, "delta");
    const int delta = cJSON_IsNumber(delta_item) ? delta_item->valueint : 0;
    cJSON_Delete(root);

    auto* self = static_cast<ApTransferServer*>(req->user_ctx);
    const bool ok = photo_move(id, delta) == 0;
    if (ok && self && self->photos_changed_callback_) {
        self->photos_changed_callback_();
    }
    SendJson(req, ok ? "{\"success\":true}" : "{\"success\":false}");
    return ok ? ESP_OK : ESP_FAIL;
}

esp_err_t ApTransferServer::PhotoShowHandler(httpd_req_t* req) {
    cJSON* root = ReadJsonBody(req);
    if (!root) {
        SendJson(req, "{\"success\":false,\"error\":\"bad_json\"}");
        return ESP_FAIL;
    }
    char id[16] = {};
    CopyJsonString(root, "id", id, sizeof(id));
    cJSON_Delete(root);

    auto* self = static_cast<ApTransferServer*>(req->user_ctx);
    const bool ok = self && self->show_photo_callback_ && self->show_photo_callback_(id);
    SendJson(req, ok ? "{\"success\":true}" : "{\"success\":false,\"error\":\"not_found\"}");
    return ok ? ESP_OK : ESP_FAIL;
}

void ApTransferServer::NotifyState(ServerState state, const std::string& message) {
    ESP_LOGI(kTag, "State: %d, message: %s", state, message.c_str());
    if (state_callback_) {
        state_callback_(state, message);
    }
}

void ApTransferServer::SetStateCallback(std::function<void(ServerState, const std::string&)> callback) {
    state_callback_ = callback;
}

void ApTransferServer::SetImageReceivedCallback(std::function<void(const char* photo_id)> callback) {
    image_received_callback_ = callback;
}

void ApTransferServer::SetSettingsChangedCallback(std::function<void(int)> callback) {
    settings_changed_callback_ = callback;
}

void ApTransferServer::SetPhotosChangedCallback(std::function<void()> callback) {
    photos_changed_callback_ = callback;
}

void ApTransferServer::SetShowPhotoCallback(std::function<bool(const std::string&)> callback) {
    show_photo_callback_ = std::move(callback);
}

}  // namespace rawdraw
