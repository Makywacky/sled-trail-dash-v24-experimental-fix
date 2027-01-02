#include <WiFi.h>
#include <WebServer.h>
#include <Update.h>

// Temporary recovery firmware. It replaces the dash UI only long enough to
// install the full V25 image using the larger OTA app slot.
static const char AP_NAME[] = "TrailDash-Bridge";
static const char AP_PASS[] = "sledtrail";
WebServer server(80);

static const char PAGE[] PROGMEM = R"HTML(
<!doctype html><html><head><meta name=viewport content="width=device-width,initial-scale=1">
<title>Trail Dash Recovery</title><style>
body{background:#111;color:#eee;font:17px system-ui;max-width:520px;margin:30px auto;padding:16px}
input,button{font:inherit;padding:12px;margin:8px 0;width:100%;box-sizing:border-box}
button{background:#176b35;color:white;border:0;border-radius:8px}
small{color:#aaa}#s{white-space:pre-wrap;color:#9f9}
</style></head><body><h2>Trail Dash Recovery</h2>
<p>Bridge firmware is running. Choose the V25 Wi-Fi file ending in <b>_update.bin</b>.</p>
<p><input id=f type=file accept=".bin,application/octet-stream"></p>
<button id=b onclick="go()">Install V25 Wi-Fi update</button><p id=s>Ready</p>
<small>Keep power connected and leave this page open. The dash will restart when complete.</small>
<script>
function go(){let f=document.getElementById('f').files[0],s=document.getElementById('s'),b=document.getElementById('b');
if(!f){s.textContent='Choose the _update.bin file first';return}
if(!f.name.endsWith('_update.bin')){s.textContent='Wrong file. Choose the file ending _update.bin';return}
let d=new FormData();d.append('firmware',f);let x=new XMLHttpRequest();b.disabled=true;s.textContent='Starting upload';
x.upload.onprogress=e=>{if(e.lengthComputable)s.textContent='Uploading '+Math.round(e.loaded/e.total*100)+'%'};
x.onload=()=>{s.textContent=x.status===200?'Update accepted. Restarting…':x.responseText;b.disabled=false};
x.onerror=()=>{s.textContent='Connection lost. Check the dash before retrying';b.disabled=false};
x.open('POST','/update');x.send(d)}
</script></body></html>)HTML";

void handleUpload() {
  HTTPUpload &upload = server.upload();
  if (upload.status == UPLOAD_FILE_START) {
    if (!Update.begin(UPDATE_SIZE_UNKNOWN, U_FLASH)) Update.printError(Serial);
  } else if (upload.status == UPLOAD_FILE_WRITE) {
    if (Update.write(upload.buf, upload.currentSize) != upload.currentSize)
      Update.printError(Serial);
  } else if (upload.status == UPLOAD_FILE_END) {
    if (Update.end(true)) Serial.printf("Update complete: %u bytes\n", upload.totalSize);
    else Update.printError(Serial);
  } else if (upload.status == UPLOAD_FILE_ABORTED) {
    Update.abort();
  }
}

void setup() {
  Serial.begin(115200);
  WiFi.mode(WIFI_AP);
  WiFi.softAP(AP_NAME, AP_PASS);
  server.on("/", HTTP_GET, []() { server.send_P(200, "text/html", PAGE); });
  server.on("/update", HTTP_POST, []() {
    bool ok = !Update.hasError();
    server.send(ok ? 200 : 500, "text/plain",
      ok ? "Firmware written. Rebooting now." : "Update failed. Check the file and retry.");
    if (ok) { delay(800); ESP.restart(); }
  }, handleUpload);
  server.onNotFound([]() { server.sendHeader("Location", "/", true); server.send(302, "text/plain", ""); });
  server.begin();
  Serial.printf("Recovery AP: %s, IP: %s\n", AP_NAME, WiFi.softAPIP().toString().c_str());
}

void loop() { server.handleClient(); delay(2); }
