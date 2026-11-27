/*
 * Embedded WebUI (Zephyr native http_server).
 *  GET  /            — dashboard: device status, ROM manager, firmware update
 *  GET  /api/status  — JSON: firmware build, uptime, battery, Wi-Fi, ROM space
 *  GET  /api/roms    — JSON list of /NAND: ROM files
 *  POST /api/upload?name=<file>&size=<bytes> — ROMs (incl. .gba) stream
 *                    into a raw ROM extent; other files stage in PSRAM
 *  POST /api/delete?name=<file> — delete
 *  POST /api/run?name=<file>    — launch a ROM
 *  POST /api/ota     — raw firmware image staged in PSRAM, checked, installed
 *  GET  /play, /ws   — remote play (WebSocket framebuffer + input)
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdio.h>
#include <string.h>
#include <zephyr/fs/fs.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/crc.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/http/server.h>
#include <zephyr/net/http/service.h>
#include <zephyr/drivers/watchdog.h>
#include <zephyr/net/websocket.h>
#include <zephyr/net/socket.h>

#include <zephyr/net/net_if.h>
#include <zephyr/net/wifi_mgmt.h>

#include "theme.h"
#include "battery.h"
#include "charger.h"
#include "emu.h"
#include "fw_install.h"
#include "menu.h"

#include "psram_buf.h"
#include "storage.h"
#include "webui.h"
#include "libretro/workspace.h"

LOG_MODULE_REGISTER(webui, LOG_LEVEL_INF);

static uint16_t webui_port = 80;

/* ---- static UI ---- */

static const uint8_t kitty_favicon[] = {
#include "kitty-favicon.inc"
};
static const char kitty_css[] =
":root{--bg:#ffffff;--bg2:#fff1f6;--bg3:#fce3ef;--border:#d6a9ba;--fg:#30212a;"
"--muted:#67515a;--subtle:#705965;--green:#17683a;--blue:#b31255;--yellow:#855600;"
"--red:#b02036;--orange:#97450c}";

static const uint8_t pikachu_favicon[] = {
#include "pikachu-favicon.inc"
};
static const char pikachu_css[] =
":root{--bg:#0d1117;--bg2:#161b22;--bg3:#1c222b;--border:#30363d;--fg:#c9d1d9;"
"--muted:#8b949e;--subtle:#6e7681;--green:#7ee787;--blue:#79c0ff;--yellow:#d29922;"
"--red:#f85149;--orange:#ffa657}";

#define WEBUI_STYLE \
"<meta charset=utf-8><meta name=viewport content='width=device-width,initial-scale=1'>" \
"<link rel=icon href=/casing.png><link rel=stylesheet href=/casing.css><style>" \
"*{box-sizing:border-box}body{background:var(--bg);color:var(--fg);" \
"font:12px/1.4 ui-monospace,Menlo,Consolas,monospace;margin:0}" \
"header{display:flex;gap:1em;align-items:center;padding:8px 14px;background:var(--bg2);" \
"border-bottom:1px solid var(--border);position:sticky;top:0;z-index:10}" \
"header h1{font-size:13px;margin:0;font-weight:600}header img{width:20px;height:20px}" \
"header .sub{font-weight:400;color:var(--subtle);font-size:11px;margin-left:.5em}" \
"header .spacer{flex:1}header a{color:var(--blue);text-decoration:none;font-size:11px}" \
"#tick{font-size:11px;color:var(--subtle)}" \
"#status{font-size:11px;color:var(--muted)}#status.live{color:var(--green)}" \
"#status.err{color:var(--red)}" \
"#batt{display:none;align-items:center;gap:5px;font-size:11px;color:var(--muted)}" \
"#batt.on{display:inline-flex}#batt .bolt{color:var(--green)}" \
"#batt .icon{position:relative;width:22px;height:11px;border:1px solid var(--muted);" \
"border-radius:2px;padding:1px}#batt .icon::after{content:'';position:absolute;right:-4px;" \
"top:3px;width:2px;height:5px;background:var(--muted)}" \
"#batt .fill{display:block;height:100%;width:0;background:var(--green)}" \
"#batt.mid .fill{background:var(--orange)}#batt.low .fill{background:var(--red)}" \
"main{padding:10px;display:grid;gap:10px;max-width:980px;margin:0 auto}" \
".row{display:grid;gap:10px;grid-template-columns:repeat(4,minmax(0,1fr))}" \
"@media(max-width:700px){.row{grid-template-columns:repeat(2,minmax(0,1fr))}}" \
".stat,.card{background:var(--bg2);border:1px solid var(--border);border-radius:6px;" \
"padding:10px 12px}" \
".stat .k{color:var(--muted);font-size:10px;text-transform:uppercase;letter-spacing:.05em}" \
".stat .v{font-size:18px;font-weight:600;margin-top:4px;white-space:nowrap;overflow:hidden;" \
"text-overflow:ellipsis}.stat .unit{font-size:11px;color:var(--subtle);margin-left:.3em;" \
"font-weight:400}.ok{color:var(--green)}.warn{color:var(--yellow)}.bad{color:var(--red)}" \
".card h2{font-size:11px;font-weight:600;letter-spacing:.04em;text-transform:uppercase;" \
"color:var(--muted);margin:0 0 8px;display:flex;gap:.5em}" \
".card h2 .sub{color:var(--subtle);font-weight:400;text-transform:none;letter-spacing:0}" \
"table{width:100%;border-collapse:collapse;font-size:11px}" \
"th,td{text-align:left;padding:4px 6px;border-bottom:1px solid var(--border)}" \
"th{color:var(--muted);font-weight:500;text-transform:uppercase;font-size:10px;" \
"letter-spacing:.04em}tr:last-child td{border-bottom:0}" \
"td.n,th.n{text-align:right;white-space:nowrap;font-variant-numeric:tabular-nums}" \
".mute{color:var(--muted)}" \
"button{font:inherit;font-size:11px;height:24px;padding:0 10px;color:var(--fg);" \
"background:var(--bg3);border:1px solid var(--border);border-radius:4px;cursor:pointer}" \
"button:hover:not(:disabled){background:var(--border)}button:disabled{color:var(--subtle);" \
"cursor:default}button.pri{color:var(--blue);border-color:var(--blue)}" \
"button.play{color:var(--green)}button.del{color:var(--red)}" \
"button.warn{color:var(--yellow);border-color:var(--yellow)}" \
"#drop{border:1px dashed var(--border);border-radius:6px;padding:18px;text-align:center;" \
"color:var(--muted)}#drop.over{border-color:var(--blue);color:var(--blue)}" \
"input[type=file]{display:none}" \
".bar{position:relative;height:14px;background:var(--bg3);border:1px solid var(--border);" \
"border-radius:3px;overflow:hidden;margin-top:8px}" \
".bar>.fill{position:absolute;left:0;top:0;bottom:0;width:0;background:var(--blue)}" \
".bar>.fill.ok{background:var(--green)}.bar>.fill.bad{background:var(--red)}" \
".bar>.fill.warn{background:var(--yellow)}.bar.thin{height:6px;margin-top:6px}" \
".msg{margin-top:6px;font-size:11px;color:var(--muted);min-height:1.4em}" \
".acts{display:flex;gap:8px;align-items:center;flex-wrap:wrap}" \
"canvas{width:480px;max-width:100%;image-rendering:pixelated;display:block;margin:0 auto;" \
"border:1px solid var(--border);border-radius:4px}</style>"

#define WEBUI_HEADER \
"<header><img src=/casing.png>" \
"<h1>blikachu pocket<span class=sub id=fwv></span></h1>" \
"<a href='/'>dashboard</a><a href='/play'>play</a><span class=spacer></span>" \
"<span id=batt><span class=bolt id=bolt style='display:none'>&#9889;</span>" \
"<span id=bpct></span><span class=icon><span class=fill id=bfill></span></span></span>" \
"<span id=tick></span><span id=status>connecting&hellip;</span></header>"

/* Header status shared by all pages: polls /api/status. */
#define WEBUI_STATUS_JS \
"const $=i=>document.getElementById(i);" \
"function fmt(n){return n>=1048576?(n/1048576).toFixed(1)+' MB':(n/1024|0)+' KB'}" \
"function esc(s){return s.replace(/[&<>\"']/g,c=>'&#'+c.charCodeAt(0)+';')}" \
"let onStatus=()=>{};" \
"async function status(){try{const r=await fetch('/api/status',{cache:'no-store'});" \
"const d=await r.json();$('status').textContent='live';$('status').className='live';" \
"$('tick').textContent=new Date().toLocaleTimeString();$('fwv').textContent=d.fw;" \
"const b=$('batt');if(d.bat>=0){b.className='on'+(d.bat<20?' low':d.bat<50?' mid':'');" \
"$('bpct').textContent=d.bat+'%';$('bfill').style.width=d.bat+'%';" \
"$('bolt').style.display=d.chg?'':'none'}onStatus(d);return d}" \
"catch(e){$('status').textContent='offline';$('status').className='err';return null}}"

static const char index_html[] =
"<!doctype html><title>BLikachu Pocket</title>" WEBUI_STYLE WEBUI_HEADER
"<main>"
"<section class=row>"
"<div class=stat><div class=k>battery</div><div class=v id=s-bat>&mdash;</div></div>"
"<div class=stat><div class=k>wi-fi</div><div class=v id=s-wifi>&mdash;</div></div>"
"<div class=stat><div class=k>rom space</div><div class=v id=s-free>&mdash;</div>"
"<div class='bar thin'><span class=fill id=s-fb></span></div></div>"
"<div class=stat><div class=k>uptime</div><div class=v id=s-up>&mdash;</div></div>"
"</section>"
"<div class=card><h2>roms <span class=sub id=rc></span></h2>"
"<table><thead><tr><th>name</th><th>system</th><th class=n>size</th><th></th></tr></thead>"
"<tbody id=list></tbody></table>"
"<div id=drop style='margin-top:10px'>drop GB / GBC / NES / SNES / GBA files here or "
"<button onclick=\"$('f').click()\">browse</button>"
"<input id=f type=file multiple accept='.gb,.gbc,.nes,.sfc,.smc,.gba'></div>"
"<div class=bar><span class=fill id=pb></span></div><div class=msg id=msg></div></div>"
"<div class=card><h2>firmware update <span class=sub>over wi-fi</span></h2>"
"<div class=acts><button onclick=\"$('fw').click()\">choose image</button>"
"<span class=mute id=fwf>MCUboot: build/firmware/zephyr/zephyr.signed.bin, "
"otherwise build/zephyr/zephyr.dfu.bin</span>"
"<span class=spacer style='flex:1'></span>"
"<button class=warn id=go disabled onclick='ota()'>install</button></div>"
"<input id=fw type=file accept='.bin'>"
"<div class=bar><span class=fill id=fpb></span></div><div class=msg id=fmsg></div></div>"
"<script>" WEBUI_STATUS_JS
"const SYS={gb:'GB',gbc:'GBC',nes:'NES',sfc:'SNES',smc:'SNES',gba:'GBA'};let R=[];"
"function uptime(ms){const s=ms/1000|0,h=s/3600|0,m=(s/60|0)%60;"
"return h?`${h}h ${m}m`:`${m}m ${s%60}s`}"
"onStatus=d=>{$('s-bat').innerHTML=d.bat<0?'&mdash;':`<span class=${d.bat<20?'bad':d.bat<50?"
"'warn':'ok'}>${d.bat}</span><span class=unit>%${d.chg?' charging':''}</span>`;"
"$('s-wifi').innerHTML=d.rssi?`<span class=${d.rssi>=-60?'ok':d.rssi>=-75?'warn':'bad'}>"
"${d.rssi}</span><span class=unit>dBm ${esc(d.ssid)} ${d.ip}</span>`:'<span class=bad>down</span>';"
"const u=d.total-d.free,p=d.total?100*u/d.total:0;"
"$('s-free').innerHTML=`${fmt(u)}<span class=unit>/ ${fmt(d.total)}</span>`;"
"$('s-fb').style.width=p+'%';$('s-fb').className='fill '+(p>=95?'bad':p>=80?'warn':'ok');"
"$('s-up').textContent=uptime(d.up)};"
"async function refresh(){try{const d=await(await fetch('/api/roms',{cache:'no-store'})).json();"
"R=d.roms;$('rc').textContent=`${R.length} files`;"
"$('list').innerHTML=R.length?R.map((f,i)=>`<tr><td>${esc(f.name)}</td>"
"<td class=mute>${SYS[f.name.split('.').pop().toLowerCase()]||''}</td>"
"<td class=n>${fmt(f.size)}</td><td class=n>"
"<button class=play onclick='play(${i})'>&#9654; play</button> "
"<button class=del onclick='del(${i})'>&#10005;</button></td></tr>`)"
".join(''):'<tr><td colspan=4 class=mute>no roms yet</td></tr>'}catch(e){}}"
"function q(i){return encodeURIComponent(R[i].name)}"
"async function del(i){if(!confirm('delete '+R[i].name+'?'))return;"
"await fetch('/api/delete?name='+q(i),{method:'POST'});refresh();status()}"
"async function play(i){$('msg').textContent='launching '+R[i].name+'...';"
"const r=await fetch('/api/run?name='+q(i),{method:'POST'});"
"if(r.ok)location.href='/play';else $('msg').textContent='launch failed'}"
"function upload(url,file,bar){bar.className='fill';return new Promise(res=>{"
"const x=new XMLHttpRequest();x.open('POST',url);"
"x.upload.onprogress=e=>{bar.style.width=(100*e.loaded/e.total)+'%'};"
"x.onload=()=>res(x.status==200?x.responseText:'http '+x.status);"
"x.onerror=()=>res('network error');x.send(file)})}"
"async function up(files){for(const f of files){let r='';"
"for(let a=1;a<=3&&r!='ok';a++){$('msg').textContent=`uploading ${f.name} (try ${a})...`;"
"r=await upload('/api/upload?name='+encodeURIComponent(f.name)+'&size='+f.size,f,$('pb'))}"
"$('pb').className='fill '+(r=='ok'?'ok':'bad');"
"$('msg').textContent=r=='ok'?f.name+' installed':f.name+' failed: '+r;refresh()}status()}"
"const D=$('drop');D.ondragover=e=>{e.preventDefault();D.classList.add('over')};"
"D.ondragleave=()=>D.classList.remove('over');"
"D.ondrop=e=>{e.preventDefault();D.classList.remove('over');up(e.dataTransfer.files)};"
"$('f').onchange=e=>up(e.target.files);"
"$('fw').onchange=e=>{const f=e.target.files[0];if(!f)return;"
"$('fwf').textContent=`${f.name} (${fmt(f.size)})`;$('go').disabled=false};"
"function sleep(ms){return new Promise(r=>setTimeout(r,ms))}"
"async function ota(){const f=$('fw').files[0],M=$('fmsg'),B=$('fpb');"
"if(!f||!confirm('install '+f.name+' and reboot?'))return;$('go').disabled=true;"
"const before=await status();M.textContent='uploading...';"
"const r=await upload('/api/ota',f,B);"
"if(r!='ok'){B.className='fill bad';M.textContent='rejected: '+r;$('go').disabled=false;return}"
"M.textContent='image accepted; installing and rebooting (watch the device screen)...';"
"let gone=false;for(const t0=Date.now();Date.now()-t0<240000;){await sleep(2000);"
"const d=await status();if(!d){gone=true;continue}"
"if(gone||(before&&d.up<before.up)){B.className='fill ok';"
"M.textContent='back online, running '+d.fw;refresh();return}}"
"B.className='fill bad';M.textContent='device did not come back within 4 min; check its screen'}"
"refresh();status();setInterval(status,5000);setInterval(refresh,30000)"
"</script></main>";

static struct http_resource_detail_static index_detail = {
	.common = {
		.type = HTTP_RESOURCE_TYPE_STATIC,
		.bitmask_of_supported_http_methods = BIT(HTTP_GET),
		.content_type = "text/html",
	},
	.static_data = index_html,
	.static_data_len = sizeof(index_html) - 1,
};

/* ---- helpers ---- */

/* "?name=foo%20bar.gb" -> "foo bar.gb" (tiny URL-decode) */
static bool query_name(struct http_client_ctx *client, char *out, size_t cap)
{
	const char *q = strchr(client->url_buffer, '?');

	if (q == NULL || strncmp(q + 1, "name=", 5) != 0) {
		return false;
	}
	q += 6;
	size_t o = 0;

	while (*q != '\0' && *q != '&' && o + 1 < cap) {
		if (*q == '%' && q[1] != '\0' && q[2] != '\0') {
			char hx[3] = {q[1], q[2], '\0'};

			out[o++] = (char)strtol(hx, NULL, 16);
			q += 3;
		} else if (*q == '+') {
			out[o++] = ' ';
			q++;
		} else {
			out[o++] = *q++;
		}
	}
	out[o] = '\0';
	/* No path tricks. */
	return o > 0 && strstr(out, "..") == NULL && strchr(out, '/') == NULL;
}

/* `size=<bytes>` from the query string, or 0. */
static size_t query_size(struct http_client_ctx *client)
{
	const char *q = strstr(client->url_buffer, "&size=");

	return q ? strtoul(q + 6, NULL, 10) : 0;
}

/* ---- GET /api/roms ---- */

/* Room for the 64-entry menu catalogue with maximum-length names. */
static BLIKACHU_BIGBUF char g_json[8192];

/* Append s as a JSON string body (no quotes); control characters dropped. */
static size_t json_str(char *out, size_t cap, const char *s)
{
	size_t o = 0;

	for (; *s != '\0' && o + 2 < cap; s++) {
		if (*s == '"' || *s == '\\') {
			out[o++] = '\\';
		} else if ((unsigned char)*s < 0x20) {
			continue;
		}
		out[o++] = *s;
	}
	out[o] = '\0';
	return o;
}

static int roms_handler(struct http_client_ctx *client, enum http_transaction_status status,
			const struct http_request_ctx *request_ctx,
			struct http_response_ctx *response_ctx, void *user_data)
{
	ARG_UNUSED(request_ctx);
	ARG_UNUSED(user_data);
	if (status != HTTP_SERVER_REQUEST_DATA_FINAL) {
		return 0;
	}

	struct fs_dir_t dir;
	struct fs_dirent ent;
	size_t o = 0;

	fs_dir_t_init(&dir);
	o += snprintf(g_json + o, sizeof(g_json) - o, "{\"free\":%llu,\"roms\":[",
		      (unsigned long long)storage_rom_free());
	if (fs_opendir(&dir, STORAGE_MOUNT_POINT) == 0) {
		bool first = true;

		while (fs_readdir(&dir, &ent) == 0 && ent.name[0] != '\0') {
			if (ent.type != FS_DIR_ENTRY_FILE || !emu_content_extension_supported(ent.name)) {
				continue;
			}
			if (o + 2 * strlen(ent.name) + 48 > sizeof(g_json)) {
				break;
			}
			char path[sizeof(STORAGE_MOUNT_POINT) + sizeof(ent.name) + 1];
			size_t size;

			snprintf(path, sizeof(path), STORAGE_MOUNT_POINT "/%s", ent.name);
			if (storage_rom_info(path, &size)) {
				continue;
			}
			o += snprintf(g_json + o, sizeof(g_json) - o, "%s{\"name\":\"",
				      first ? "" : ",");
			o += json_str(g_json + o, sizeof(g_json) - o, ent.name);
			o += snprintf(g_json + o, sizeof(g_json) - o, "\",\"size\":%u}",
				      (unsigned)size);
			first = false;
		}
		fs_closedir(&dir);
	}
	o += snprintf(g_json + o, sizeof(g_json) - o, "]}");

	response_ctx->body = (uint8_t *)g_json;
	response_ctx->body_len = o;
	response_ctx->final_chunk = true;
	return 0;
}

/* ---- GET /api/status ---- */

static BLIKACHU_BIGBUF char g_status_json[256];

static int status_handler(struct http_client_ctx *client, enum http_transaction_status status,
			  const struct http_request_ctx *request_ctx,
			  struct http_response_ctx *response_ctx, void *user_data)
{
	ARG_UNUSED(client);
	ARG_UNUSED(request_ctx);
	ARG_UNUSED(user_data);
	if (status != HTTP_SERVER_REQUEST_DATA_FINAL) {
		return 0;
	}

	struct net_if *iface = net_if_get_first_wifi();
	struct wifi_iface_status ws = {0};
	char ssid[2 * WIFI_SSID_MAX_LEN + 1] = "";
	char ip[NET_IPV4_ADDR_LEN] = "";
	int rssi = 0;

	if (iface != NULL &&
	    net_mgmt(NET_REQUEST_WIFI_IFACE_STATUS, iface, &ws, sizeof(ws)) == 0 &&
	    ws.state >= WIFI_STATE_COMPLETED && ws.iface_mode == WIFI_MODE_INFRA) {
		char raw[WIFI_SSID_MAX_LEN + 1];

		memcpy(raw, ws.ssid, MIN(ws.ssid_len, WIFI_SSID_MAX_LEN));
		raw[MIN(ws.ssid_len, WIFI_SSID_MAX_LEN)] = '\0';
		json_str(ssid, sizeof(ssid), raw);
		rssi = ws.rssi;

		struct net_if_ipv4 *ipv4 = iface->config.ip.ipv4;

		if (ipv4 != NULL) {
			net_addr_ntop(AF_INET, &ipv4->unicast[0].ipv4.address.in_addr,
				      ip, sizeof(ip));
		}
	}

	int n = snprintf(g_status_json, sizeof(g_status_json),
			 "{\"fw\":\"%s\",\"up\":%lld,\"bat\":%d,\"chg\":%s,"
			 "\"rssi\":%d,\"ssid\":\"%s\",\"ip\":\"%s\",\"free\":%llu,\"total\":%llu}",
			 __DATE__ " " __TIME__, (long long)k_uptime_get(),
			 battery_cached_percent(), charger_input_present() ? "true" : "false",
			 rssi, ssid, ip, (unsigned long long)storage_rom_free(),
			 (unsigned long long)storage_rom_total());

	response_ctx->body = (uint8_t *)g_status_json;
	response_ctx->body_len = MIN((size_t)n, sizeof(g_status_json) - 1);
	response_ctx->final_chunk = true;
	return 0;
}

/* ---- POST /api/upload?name= ---- */

/* Uploads stage into PSRAM before committing verified ROM extents or files. */
#define UPLOAD_MAX LR_STAGING_BYTES
#define g_up_buf ((uint8_t *)lr_workspace_data())
uint8_t *webui_staging_buf(size_t *cap)
{
	*cap = UPLOAD_MAX;
	return g_up_buf;
}

uint8_t *webui_staging_claim(size_t *cap)
{
	emu_quit();
	emu_wait();
	uint8_t *buf = lr_workspace_claim(LR_WORKSPACE_STAGING);

	*cap = buf ? UPLOAD_MAX : 0;
	return buf;
}

void webui_staging_release(void)
{
	if (!lr_workspace_release(LR_WORKSPACE_STAGING)) {
		LOG_ERR("staging release without ownership");
	}
}

static char g_up_path[96];
static bool g_up_active;
static bool g_up_ota; /* the staged body is a firmware image, not a file */
static bool g_up_rom; /* streamed straight into a ROM extent, not staged */
static size_t g_up_len;
static const void *g_up_client; /* owner of the in-flight upload */

/* resetinfo.c: the BL61x wdt tops out at 1.9 s; multi-MB flash
 * commits and filesystem updates legitimately run longer.
 */
extern void resetinfo_wdt_pause(void);
extern void resetinfo_wdt_resume(void);

static int up_commit(void)
{
	int rc = storage_mount();
	if (rc) {
		return rc;
	}
	/* Ordinary files (including OTA images) are published only after a
	 * complete synced write, preserving the previous file on interruption.
	 */
	const char *temp = STORAGE_MOUNT_POINT "/.upload.tmp";
	struct fs_file_t f;
	struct fs_statvfs sv;

	if (fs_statvfs(STORAGE_MOUNT_POINT, &sv) ||
	    (uint64_t)sv.f_bfree * sv.f_frsize < g_up_len + 64 * 1024) {
		return -ENOSPC;
	}
	storage_guard_lock();
	resetinfo_wdt_pause();
	fs_file_t_init(&f);
	rc = fs_open(&f, temp, FS_O_CREATE | FS_O_WRITE | FS_O_TRUNC);
	if (!rc) {
		for (size_t off = 0; !rc && off < g_up_len;) {
			size_t chunk = MIN((size_t)(16 * 1024), g_up_len - off);
			ssize_t wr = fs_write(&f, g_up_buf + off, chunk);
			if (wr != (ssize_t)chunk) {
				rc = -EIO;
			} else {
				off += chunk;
			}
			k_sleep(K_MSEC(1));
		}
		if (!rc) {
			rc = fs_sync(&f);
		}
		int close_rc = fs_close(&f);
		if (!rc) {
			rc = close_rc;
		}
	}
	if (!rc) {
		rc = fs_rename(temp, g_up_path);
	}
	resetinfo_wdt_resume();
	storage_guard_unlock();
	LOG_INF("upload: commit %s (%zu bytes) rc=%d", g_up_path, g_up_len, rc);
	return rc;
}

/* OTA: the response goes out first, then the staged image is installed
 * (fw_install() never returns; it ends in a reset). The staging buffer
 * stays claimed until then.
 */
static size_t g_ota_len;

static void ota_work_fn(struct k_work *w)
{
	ARG_UNUSED(w);
	LOG_INF("ota: installing %zu bytes", g_ota_len);
	fw_install(g_up_buf, g_ota_len);
}
static K_WORK_DELAYABLE_DEFINE(g_ota_work, ota_work_fn);

static int ota_finish(void)
{
	size_t len = g_up_len;
	int rc = fw_image_check(g_up_buf, &len);

	if (rc) {
		LOG_ERR("ota: image rejected (%zu bytes): %d", g_up_len, rc);
		webui_staging_release();
		return rc;
	}
	g_ota_len = len;
	k_work_schedule(&g_ota_work, K_MSEC(800));
	return 0;
}

/* Abandon the in-flight upload and release what it holds. */
static void up_drop(void)
{
	g_up_active = false;
	if (g_up_rom) {
		storage_rom_stream_abort();
	} else {
		webui_staging_release();
	}
}

static int upload_handler(struct http_client_ctx *client, enum http_transaction_status status,
			  const struct http_request_ctx *request_ctx,
			  struct http_response_ctx *response_ctx, void *user_data)
{
	bool ota = user_data != NULL;

	if (status == HTTP_SERVER_TRANSACTION_ABORTED) {
		if (g_up_active && client == g_up_client) {
			up_drop();
		}
		return 0;
	}
	if (status == HTTP_SERVER_TRANSACTION_COMPLETE) {
		return 0;
	}

	/* A different client means the previous transfer died without a
	 * clean ABORT (zombie slot) — its staged state is garbage.
	 */
	if (g_up_active && client != g_up_client) {
		LOG_WRN("upload: stale transfer dropped (%zu bytes)", g_up_len);
		up_drop();
	}

	if (!g_up_active) {
		char name[64];

		if (!ota && !query_name(client, name, sizeof(name))) {
			return -EINVAL;
		}
		size_t cap;

		if (!ota) {
			snprintf(g_up_path, sizeof(g_up_path), STORAGE_MOUNT_POINT "/%s", name);
		}
		g_up_rom = !ota && emu_content_extension_supported(g_up_path);
		if (g_up_rom) {
			/* ROMs stream into their extent: no size limit but the
			 * partition's free space. */
			emu_quit();
			emu_wait();
			int rc = storage_rom_stream_begin(g_up_path, query_size(client));

			if (rc) {
				LOG_WRN("upload: %s rejected: %d", g_up_path, rc);
				return rc;
			}
		} else if (webui_staging_claim(&cap) == NULL) {
			return -EBUSY;
		}
		g_up_client = client;
		g_up_ota = ota;
		g_up_active = true;
		g_up_len = 0;
		LOG_INF("upload: %s", ota ? "firmware image" : g_up_path);
	}

	if (request_ctx->data_len > 0) {
		if (g_up_rom) {
			int rc = storage_rom_stream_write(request_ctx->data, request_ctx->data_len);

			if (rc) {
				up_drop();
				return rc;
			}
		} else if (g_up_len + request_ctx->data_len > UPLOAD_MAX) {
			up_drop();
			return -EFBIG;
		} else {
			memcpy(&g_up_buf[g_up_len], request_ctx->data, request_ctx->data_len);
		}
		if ((g_up_len / (128 * 1024)) !=
		    ((g_up_len + request_ctx->data_len) / (128 * 1024))) {
			LOG_INF("upload: %zu KB", (g_up_len + request_ctx->data_len) / 1024);
		}
		g_up_len += request_ctx->data_len;
	}

	if (status == HTTP_SERVER_REQUEST_DATA_FINAL && g_up_ota) {
		static const char invalid[] = "err:not a valid firmware image";
		int rc = ota_finish();

		g_up_active = false;
		response_ctx->body = (uint8_t *)(rc == 0 ? "ok" : invalid);
		response_ctx->body_len = rc == 0 ? 2 : sizeof(invalid) - 1;
		response_ctx->final_chunk = true;
	} else if (status == HTTP_SERVER_REQUEST_DATA_FINAL) {
		/* Commit synchronously (64K bursts + breathers so the
		 * watchdog feeder and the radio get scheduled between
		 * the IRQ-locked flash windows) — "ok" means the file
		 * is really on disk.
		 */
		int rc;
		static char cmsg[24];

		if (g_up_rom) {
			rc = storage_rom_stream_finish();
		} else {
			rc = up_commit();
			webui_staging_release();
		}
		g_up_active = false;
		if (!rc && g_up_rom) {
			menu_refresh();
		}
		snprintf(cmsg, sizeof(cmsg), rc == 0 ? "ok" : "err:%d", rc);
		response_ctx->body = (uint8_t *)cmsg;
		response_ctx->body_len = strlen(cmsg);
		response_ctx->final_chunk = true;
	}
	return 0;
}

/* ---- POST /api/delete?name= ---- */

static int delete_handler(struct http_client_ctx *client, enum http_transaction_status status,
			  const struct http_request_ctx *request_ctx,
			  struct http_response_ctx *response_ctx, void *user_data)
{
	ARG_UNUSED(request_ctx);
	ARG_UNUSED(user_data);
	if (status != HTTP_SERVER_REQUEST_DATA_FINAL) {
		return 0;
	}

	char name[64];
	char path[96];

	if (!query_name(client, name, sizeof(name))) {
		return -EINVAL;
	}
	storage_guard_lock();
	if (lr_workspace_core_owned()) {
		storage_guard_unlock();
		return -EBUSY;
	}
	snprintf(path, sizeof(path), STORAGE_MOUNT_POINT "/%s", name);
	resetinfo_wdt_pause();
	int rc = fs_unlink(path);

	resetinfo_wdt_resume();
	storage_guard_unlock();
	if (!rc && emu_content_extension_supported(name)) {
		menu_refresh();
	}

	LOG_INF("delete %s: %d", path, rc);
	response_ctx->body = (uint8_t *)(rc == 0 ? "ok" : "err");
	response_ctx->body_len = rc == 0 ? 2 : 3;
	response_ctx->final_chunk = true;
	return 0;
}

/* ---- remote play: /play page + /ws frame/input socket ---- */

static const char play_html[] =
"<!doctype html><title>BLikachu Pocket Play</title>" WEBUI_STYLE WEBUI_HEADER
"<main><div class=card>"
"<canvas id=c width=240 height=216></canvas>"
"<p style='text-align:center;color:var(--muted)'>arrows = d-pad &nbsp; Z=A &nbsp; X=B &nbsp; "
"Enter=START &nbsp; Shift=SELECT &nbsp; A=X S=Y Q=L W=R</p></div>"
"<script>"
"const cv=document.getElementById('c'),cx=cv.getContext('2d'),"
"st=document.getElementById('status'),im=cx.createImageData(240,216);"
"let ws,t0=0,n=0,retry=0;"
"function connect(){ws=new WebSocket(`ws://${location.host}/ws`);ws.binaryType='arraybuffer';"
"ws.onopen=()=>{retry=0;st.textContent='live';st.className='live'};"
"ws.onclose=()=>{st.textContent=`reconnecting (${++retry})...`;st.className='err';"
"setTimeout(connect,Math.min(500*retry,3000))};"
"ws.onmessage=e=>{const u=new Uint8Array(e.data);"
"if(u[0]==0xAA){aud(u.subarray(1));return}"
"if(u[0]!==5)return;const px=im.data;"
"function put(p,rgb){px[p]=(rgb>>11&31)<<3;px[p+1]=(rgb>>5&63)<<2;px[p+2]=(rgb&31)<<3;px[p+3]=255}"
"for(let i=1;i+3<=u.length;){const y=u[i],k=u[i+1]>>7,l=(u[i+1]&127)<<8|u[i+2],e=i+3+l;"
"let p=y*960;i+=3;"
"if(k){for(;i<e;i+=3){const rgb=(u[i+1]<<8)|u[i+2];for(let r=u[i];r--;p+=4)put(p,rgb)}}"
"else{for(;i<e;i+=2,p+=4)put(p,(u[i]<<8)|u[i+1])}}"
"cx.putImageData(im,0,0);n++;"
"if(!t0)t0=performance.now();"
"if(n%60==0)st.textContent=`live ${(n*1000/(performance.now()-t0)).toFixed(1)} fps`}};"
"const KM={ArrowUp:4,ArrowDown:5,ArrowLeft:6,ArrowRight:7,z:8,x:0,a:9,s:1,q:10,w:11,Enter:3,Shift:2};"
"function key(e,down){const m=KM[e.key];if(m===undefined)return;e.preventDefault();"
"if(ws.readyState==1)ws.send(new Uint8Array([0x4b,m,down?1:0]))}"
"onkeydown=e=>{if(!e.repeat)key(e,1)};onkeyup=e=>key(e,0);"
"let ac,at=0;"
"function aud(pcm){if(!ac){try{ac=new AudioContext()}catch(e){return}}"
"if(ac.state=='suspended')ac.resume();"
"const b=ac.createBuffer(1,pcm.length,10000),d=b.getChannelData(0);"
"for(let i=0;i<pcm.length;i++)d[i]=(pcm[i]-128)/128;"
"const src=ac.createBufferSource();src.buffer=b;src.connect(ac.destination);"
"if(at<ac.currentTime)at=ac.currentTime+0.05;"
"src.start(at);at+=b.duration}"
"connect();"
"</script></main>";

static struct http_resource_detail_static play_detail = {
	.common = {
		.type = HTTP_RESOURCE_TYPE_STATIC,
		.bitmask_of_supported_http_methods = BIT(HTTP_GET),
		.content_type = "text/html",
	},
	.static_data = play_html,
	.static_data_len = sizeof(play_html) - 1,
};

static uint8_t g_ws_rxbuf[128];
/* CRC of each row last sent to the player: only changed rows go out. */
static BLIKACHU_BIGBUF uint32_t g_ws_row_crc[216];
static BLIKACHU_BIGBUF uint8_t g_ws_audio[1 + 4096];
static int g_ws_sock = -1;
static struct k_sem g_ws_go;

/* One binary message per frame: [5] then, for each row that changed since
 * the last message, [row][kind << 7 | len >> 8][len & 0xff][len bytes].
 * Kind 1 is run-length coded: [count][big-endian RGB565 pixel] pairs; kind
 * 0 is the raw row when runs do not make it smaller. Rows are batched into
 * g_ws_out so each network send carries several. Nothing is sent when no
 * row changed.
 */
#define WS_ROW_BYTES (240 * 2)
static BLIKACHU_BIGBUF uint8_t g_ws_out[4096];

static size_t ws_rle_row(const uint16_t *px, uint8_t *out)
{
	size_t o = 0;

	for (unsigned x = 0; x < 240;) {
		unsigned run = 1;

		while (x + run < 240 && run < 255 && px[x + run] == px[x]) {
			run++;
		}
		if (o + 3 > WS_ROW_BYTES) {
			return SIZE_MAX; /* no smaller than raw */
		}
		out[o++] = run;
		memcpy(&out[o], &px[x], 2);
		o += 2;
		x += run;
	}
	return o;
}

static int ws_send_changed_rows(int sock, const uint16_t *pixels)
{
	static const uint16_t black[240];
	size_t fill = 0;
	bool started = false;
	int rc = 0;

	for (unsigned y = 0; y < 216 && rc >= 0; y++) {
		const uint16_t *row = pixels ? &pixels[y * 240] : black;
		uint32_t crc = crc32_ieee((const uint8_t *)row, WS_ROW_BYTES);

		if (crc == g_ws_row_crc[y]) {
			continue;
		}
		g_ws_row_crc[y] = crc;
		if (fill + 3 + WS_ROW_BYTES > sizeof(g_ws_out)) {
			rc = websocket_send_msg(sock, g_ws_out, fill,
						started ? WEBSOCKET_OPCODE_CONTINUE
							: WEBSOCKET_OPCODE_DATA_BINARY,
						false, false, 5000);
			started = true;
			fill = 0;
		}
		if (!started && fill == 0) {
			g_ws_out[fill++] = 5;
		}
		uint8_t *hdr = &g_ws_out[fill];
		size_t len = ws_rle_row(row, hdr + 3);
		unsigned kind = 1;

		if (len == SIZE_MAX) {
			memcpy(hdr + 3, row, WS_ROW_BYTES);
			len = WS_ROW_BYTES;
			kind = 0;
		}
		hdr[0] = y;
		hdr[1] = (kind << 7) | (len >> 8);
		hdr[2] = len & 0xff;
		fill += 3 + len;
	}
	if (rc >= 0 && (started || fill > 0)) {
		rc = websocket_send_msg(sock, g_ws_out, fill,
					started ? WEBSOCKET_OPCODE_CONTINUE : WEBSOCKET_OPCODE_DATA_BINARY,
					false, true, 5000);
	}
	return rc;
}

static void ws_play_thread(void *a, void *b, void *c)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);
	k_sem_init(&g_ws_go, 0, 1);
	for (;;) {
		k_sem_take(&g_ws_go, K_FOREVER);
		int sock = g_ws_sock;

		if (sock < 0) {
			continue;
		}
		LOG_INF("play: client on sock %d", sock);
		memset(g_ws_row_crc, 0xff, sizeof(g_ws_row_crc)); /* first frame: every row */
		emu_audio_tap_enable(true);
		/* WiFi power-save batches traffic to ~beacon intervals —
		 * that (not bandwidth) caps the frame rate. Latency mode
		 * while a player is connected, PS back on after.
		 */
		{
			struct net_if *ifc = net_if_get_first_wifi();
			struct wifi_ps_params ps = { .enabled = WIFI_PS_DISABLED };

			if (ifc != NULL) {
				(void)net_mgmt(NET_REQUEST_WIFI_PS, ifc, &ps, sizeof(ps));
			}
		}
		/* Server-push: frames go out on our own clock — the old
		 * request-reply shape paid a full RTT per frame and capped
		 * everything at ~5 fps regardless of frame size. The recv
		 * doubles as the pacer (keys arrive instantly, timeout
		 * paces pushes; consecutive timeouts are fine).
		 */
		int idle_errs = 0;
		int64_t last_push = 0;

		for (;;) {
			uint32_t msg_type = 0;
			uint64_t remaining;
			int len = websocket_recv_msg(sock, g_ws_rxbuf, sizeof(g_ws_rxbuf),
						     &msg_type, &remaining, 15);

			if (len == -EAGAIN || len == -ETIMEDOUT || len == -EWOULDBLOCK) {
				len = 0; /* no input this tick — still push */
			} else if (len < 0) {
				if (++idle_errs > 3) {
					break;
				}
				len = 0;
			} else {
				idle_errs = 0;
			}
			if ((msg_type & WEBSOCKET_FLAG_CLOSE) != 0) {
				break;
			}
			if ((msg_type & WEBSOCKET_FLAG_PING) != 0) {
				(void)websocket_send_msg(sock, g_ws_rxbuf, len,
							 WEBSOCKET_OPCODE_PONG, false,
							 true, 2000);
				continue;
			}
			if (len >= 3 && g_ws_rxbuf[0] == 'K') {
				emu_retro_button(g_ws_rxbuf[1], g_ws_rxbuf[2] != 0);
				continue;
			}
			/* At most 15 frames/s: the link carries less, and every
			 * encoded frame takes CPU from the running core. */
			if (k_uptime_get() - last_push < 66) {
				continue;
			}
			last_push = k_uptime_get();
			{

				/* audio as its own message: measured faster
				 * than merging (smaller video msgs win).
				 */
				g_ws_audio[0] = 0xAA;
				{
					size_t a = emu_audio_tap_read(&g_ws_audio[1],
								      sizeof(g_ws_audio) - 1);

					if (a > 0) {
						(void)websocket_send_msg(sock, g_ws_audio, 1 + a,
									 WEBSOCKET_OPCODE_DATA_BINARY,
									 false, true, 2000);
					}
				}

				uint16_t *pixels;
				int snapshot = emu_frame_snapshot_acquire(&pixels);
				if (snapshot == -ENOMEM) {
					continue;
				}
				int src = ws_send_changed_rows(sock, pixels);
				emu_frame_snapshot_release(pixels);

				if (src < 0) {
					LOG_WRN("play: frame send failed: %d", src);
					break;
				}
			}
		}
		emu_audio_tap_enable(false);
		{
			struct net_if *ifc = net_if_get_first_wifi();
			struct wifi_ps_params ps = { .enabled = WIFI_PS_ENABLED };

			if (ifc != NULL) {
				(void)net_mgmt(NET_REQUEST_WIFI_PS, ifc, &ps, sizeof(ps));
			}
		}
		LOG_INF("play: client gone");
		(void)websocket_unregister(sock);
		/* only clear if a takeover hasn't already replaced us */
		if (g_ws_sock == sock) {
			g_ws_sock = -1;
		} else if (g_ws_sock >= 0) {
			k_sem_give(&g_ws_go); /* serve the new client */
		}
	}
}
/* Above the emulator (10): a running core never idles, and the stream
 * would otherwise get no CPU while a game plays. */
K_THREAD_DEFINE(ws_play_tid, 2048, ws_play_thread, NULL, NULL, NULL,
		K_PRIO_PREEMPT(9), 0, 0);

static int ws_play_setup(int sock, struct http_request_ctx *request_ctx, void *user_data)
{
	ARG_UNUSED(request_ctx);
	ARG_UNUSED(user_data);
	/* Single player: a new connection TAKES OVER — closing the old
	 * socket unblocks the streamer thread mid-recv/send. Refusing
	 * with -EBUSY instead created a permanent jam once a zombie
	 * session held the slot (browser reconnect spiral).
	 */
	int old = g_ws_sock;

	if (old >= 0) {
		/* shutdown (not close!) — unblocks the streamer's recv;
		 * it then unregisters/closes the fd it owns. Closing here
		 * yanked an fd the server core still referenced.
		 */
		LOG_INF("play: kicking stale client (sock %d)", old);
		(void)zsock_shutdown(old, ZSOCK_SHUT_RDWR);
	}
	g_ws_sock = sock;
	k_sem_give(&g_ws_go);
	return 0;
}

static uint8_t g_ws_upgrade_buf[256];

static struct http_resource_detail_websocket ws_play_detail = {
	.common = {
		.type = HTTP_RESOURCE_TYPE_WEBSOCKET,
		.bitmask_of_supported_http_methods = BIT(HTTP_GET),
	},
	.cb = ws_play_setup,
	.data_buffer = g_ws_upgrade_buf,
	.data_buffer_len = sizeof(g_ws_upgrade_buf),
};

/* Launch a ROM (webui play button). */
static int run_handler(struct http_client_ctx *client, enum http_transaction_status status,
		       const struct http_request_ctx *request_ctx,
		       struct http_response_ctx *response_ctx, void *user_data)
{
	ARG_UNUSED(request_ctx);
	ARG_UNUSED(user_data);
	if (status != HTTP_SERVER_REQUEST_DATA_FINAL) {
		return 0;
	}

	char name[64];

	if (!query_name(client, name, sizeof(name))) {
		return -EINVAL;
	}
	if (emu_shell_launch(name) != 0) {
		return -EIO;
	}
	response_ctx->body = (uint8_t *)"ok";
	response_ctx->body_len = 2;
	response_ctx->final_chunk = true;
	return 0;
}

static struct http_resource_detail_dynamic run_detail = {
	.common = {
		.type = HTTP_RESOURCE_TYPE_DYNAMIC,
		.bitmask_of_supported_http_methods = BIT(HTTP_POST),
	},
	.cb = run_handler,
};

/* Non-NULL user_data selects the firmware-image path of upload_handler. */
static struct http_resource_detail_dynamic ota_detail = {
	.common = {
		.type = HTTP_RESOURCE_TYPE_DYNAMIC,
		.bitmask_of_supported_http_methods = BIT(HTTP_POST) | BIT(HTTP_PUT),
	},
	.cb = upload_handler,
	.user_data = &g_ota_len,
};

static struct http_resource_detail_dynamic status_detail = {
	.common = {
		.type = HTTP_RESOURCE_TYPE_DYNAMIC,
		.bitmask_of_supported_http_methods = BIT(HTTP_GET),
		.content_type = "application/json",
	},
	.cb = status_handler,
};

static struct http_resource_detail_dynamic roms_detail = {
	.common = {
		.type = HTTP_RESOURCE_TYPE_DYNAMIC,
		.bitmask_of_supported_http_methods = BIT(HTTP_GET),
	},
	.cb = roms_handler,
};

static struct http_resource_detail_dynamic upload_detail = {
	.common = {
		.type = HTTP_RESOURCE_TYPE_DYNAMIC,
		.bitmask_of_supported_http_methods = BIT(HTTP_POST) | BIT(HTTP_PUT),
	},
	.cb = upload_handler,
};

static struct http_resource_detail_dynamic delete_detail = {
	.common = {
		.type = HTTP_RESOURCE_TYPE_DYNAMIC,
		.bitmask_of_supported_http_methods = BIT(HTTP_POST),
	},
	.cb = delete_handler,
};

HTTP_SERVICE_DEFINE(webui, "0.0.0.0", &webui_port, 1, 2, NULL, NULL, NULL);

static struct http_resource_detail_static casing_css = {
	.common = { .type = HTTP_RESOURCE_TYPE_STATIC, .bitmask_of_supported_http_methods = BIT(HTTP_GET),
		    .content_type = "text/css" },
};
static struct http_resource_detail_static casing_icon = {
	.common = { .type = HTTP_RESOURCE_TYPE_STATIC, .bitmask_of_supported_http_methods = BIT(HTTP_GET),
		    .content_type = "image/png" },
};
HTTP_RESOURCE_DEFINE(webui_casing_css, webui, "/casing.css", &casing_css);
HTTP_RESOURCE_DEFINE(webui_casing_icon, webui, "/casing.png", &casing_icon);
HTTP_RESOURCE_DEFINE(webui_index, webui, "/", &index_detail);
HTTP_RESOURCE_DEFINE(webui_status, webui, "/api/status", &status_detail);
HTTP_RESOURCE_DEFINE(webui_roms, webui, "/api/roms", &roms_detail);
HTTP_RESOURCE_DEFINE(webui_upload, webui, "/api/upload*", &upload_detail);
HTTP_RESOURCE_DEFINE(webui_delete, webui, "/api/delete*", &delete_detail);
HTTP_RESOURCE_DEFINE(webui_play, webui, "/play", &play_detail);
HTTP_RESOURCE_DEFINE(webui_ws, webui, "/ws", &ws_play_detail);
HTTP_RESOURCE_DEFINE(webui_run, webui, "/api/run*", &run_detail);
HTTP_RESOURCE_DEFINE(webui_ota, webui, "/api/ota", &ota_detail);

static int webui_init(void)
{
	casing_icon.static_data = theme_hello_kitty ? kitty_favicon : pikachu_favicon;
	casing_icon.static_data_len = theme_hello_kitty ? sizeof(kitty_favicon) : sizeof(pikachu_favicon);
	casing_css.static_data = theme_hello_kitty ? kitty_css : pikachu_css;
	casing_css.static_data_len = theme_hello_kitty ? sizeof(kitty_css) - 1 : sizeof(pikachu_css) - 1;
	http_server_start();
	return 0;
}
SYS_INIT(webui_init, APPLICATION, 96);
