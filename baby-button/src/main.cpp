#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <LittleFS.h>
#include <DNSServer.h>
#include <M5Unified.h>

const char *SSID = "LittleButton-Test";
const char *PASSWORD = "button123"; // ponytail: same for every unit; give each toy its own before selling
// Finish turns the button's Wi-Fi off for this long: losing the network is the only thing that
// sends a phone back to its home Wi-Fi. Then it comes back for next time.
// ponytail: always on otherwise (~100 mA); add an idle shut-off once it runs on batteries.
const uint32_t WIFI_PAUSE_MS = 60 * 1000;
const char *AUDIO = "/voice.wav";
const char *TEMP = "/upload.tmp";
const char *NAME_FILE = "/name.txt";
const char *DEFAULT_NAME = "My sound";
const size_t MAX_NAME_BYTES = 160; // page allows 40 characters; emoji can be 4 bytes each
const uint32_t RATE = 16000;
const uint32_t MAX_SECONDS = 5;
const size_t MAX_BYTES = 44 + RATE * 2 * MAX_SECONDS;
const uint8_t VOLUME = 150; // 0-255. ponytail: full for testing; turn down for a baby's ears
uint8_t *sound = nullptr;   // whole WAV lives here while playing; allocated once in PSRAM

WebServer server(80);
DNSServer dns; // answers every name with our address, so phones pop the page up on joining
File incoming;
bool uploadOK = false;
size_t received = 0;
String uploadError;
uint32_t wifiOffAt = 0;  // 0 = not scheduled
uint32_t wifiBackAt = 0; // 0 = not scheduled

// Keep the webpage in firmware so no separate filesystem upload is needed.
const char PAGE[] PROGMEM = R"HTML(
<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>Little Button</title>
<style>
body { font: 17px/1.45 system-ui, sans-serif; max-width: 480px; margin: 24px auto; padding: 0 18px; color: #203047; background: #fafafa; }
section { background: white; border: 1px solid #ddd; border-radius: 14px; padding: 16px; margin: 16px 0; }
h2 { font-size: 1.15em; margin: 0 0 8px; }
.pick { display: block; text-align: center; background: #245c9e; color: white; border-radius: 10px; padding: 14px; font-weight: 600; cursor: pointer; }
.pick input { display: none; } .pick + .pick { margin-top: 10px; }
.pick.alt { background: white; color: #245c9e; border: 2px solid #245c9e; }
audio { width: 100%; } ol { padding-left: 1.3em; } li { margin: 4px 0; }
details { border-top: 1px solid #eee; padding: 10px 0 0; margin-top: 10px; } summary { font-weight: 600; cursor: pointer; }
#confirm { margin-top: 14px; } #confirm label { font-weight: 600; }
#name { display: block; box-sizing: border-box; width: 100%; font: inherit; padding: 12px; margin: 6px 0 10px; border: 2px solid #ccd; border-radius: 10px; }
button.pick { width: 100%; border: 0; font: inherit; font-weight: 600; } button:disabled { opacity: .5; }
#status { overflow-wrap: anywhere; font-weight: 600; } small { color: #526070; }
</style>
</head>
<body>
<h1>Little Button</h1>

<section>
<h2 id="current">Current sound</h2>
<audio id="player" controls></audio>
<p id="saved" role="status"><small>Loading...</small></p>
</section>

<section>
<h2>Change the sound</h2>
<label class="pick">Record a video
<input type="file" accept="video/*" capture="user">
</label>
<label class="pick alt">Upload a file
<input type="file" accept="audio/*,video/*">
</label>
<form id="confirm" hidden>
<label for="name">Name this sound</label>
<input id="name" maxlength="40" placeholder="My sound" autocomplete="off" enterkeyhint="send">
<button class="pick" id="send">Upload to button</button>
</form>
<p id="status" role="status"></p>
<p><small>Record a video and say your message. Only the sound is kept, so point the camera anywhere. Or upload any video, voice memo, or song you already have. Up to 5 seconds are used, starting from the first sound.</small></p>

<details>
<summary>Tips</summary>
<ul>
<li>Hold the phone about a hand's width from your mouth.</li>
<li>Short clips upload fastest.</li>
</ul>
</details>
</section>

<section>
<p>All done? Tap Finish and your phone will go back to your own Wi-Fi.</p>
<button class="pick alt" id="finish">Finish</button>
</section>

<script>
const fileInputs = document.querySelectorAll('input[type=file]');
const status = document.getElementById('status');
const saved = document.getElementById('saved');
const player = document.getElementById('player');
const current = document.getElementById('current');
const confirmForm = document.getElementById('confirm');
const nameInput = document.getElementById('name');
const sendButton = document.getElementById('send');
let chosenFile;
const finishButton = document.getElementById('finish');
// Wired up first so nothing else on the page can stop it working.
// The button turns its Wi-Fi off, which is what sends the phone back to its own Wi-Fi.
finishButton.onclick = () => {
  // Don't wait for the reply: the page changes right away even if the request is slow.
  fetch('/finish', {method: 'POST', keepalive: true}).catch(() => {});
  document.body.innerHTML = '<h1>All done!</h1><p>Your phone will go back to your own Wi-Fi in a moment. ' +
    'You can close this page.</p><p><small>To change the sound again, wait a minute, then scan the two codes again.</small></p>';
  window.close(); // browsers usually only allow this for script-opened tabs; the message above covers the rest
};
let playbackURL;
const RATE = 16000;
const MAX_SECONDS = 5;
const SILENCE = 0.02;        // ponytail: fixed loudness threshold; make adaptive if noisy rooms clip speech
const MAX_FILE_MB = 200;     // phones hold the whole file in memory while decoding

// First sample louder than SILENCE, minus a 0.1 s lead-in. 0 if it's all quiet.
function speechStart(channels) {
  for (let i = 0; i < channels[0].length; i++)
    for (const ch of channels) if (Math.abs(ch[i]) > SILENCE) return Math.max(0, i - RATE / 10);
  return 0;
}

function encodeWav(decoded) {
  if (decoded.sampleRate !== RATE) throw new Error('Unexpected decoded sample rate');
  const channels = Array.from({length: decoded.numberOfChannels}, (_, i) => decoded.getChannelData(i));
  const start = speechStart(channels);
  const n = Math.min(decoded.length - start, RATE * MAX_SECONDS);
  if (n <= 0) throw new Error('no sound found');
  const buffer = new ArrayBuffer(44 + n * 2);
  const v = new DataView(buffer);
  function str(offset, s) {
    for (let i = 0; i < s.length; i++) v.setUint8(offset + i, s.charCodeAt(i));
  }
  str(0, 'RIFF'); v.setUint32(4, 36 + n * 2, true);
  str(8, 'WAVE'); str(12, 'fmt ');
  v.setUint32(16, 16, true); v.setUint16(20, 1, true);
  v.setUint16(22, 1, true); v.setUint32(24, RATE, true);
  v.setUint32(28, RATE * 2, true); v.setUint16(32, 2, true);
  v.setUint16(34, 16, true); str(36, 'data'); v.setUint32(40, n * 2, true);
  for (let i = 0; i < n; i++) {
    let sample = 0;
    for (const ch of channels) sample += ch[start + i];
    sample = Math.max(-1, Math.min(1, sample / channels.length));
    v.setInt16(44 + i * 2, Math.round(sample * (sample < 0 ? 32768 : 32767)), true);
  }
  return {wav: new Blob([buffer], {type: 'audio/wav'}), trimmed: decoded.length - start > n};
}

async function fetchSaved() {
  try {
    const response = await fetch('/audio?ts=' + Date.now(), {cache: 'no-store'});
    if (response.status === 404) { saved.textContent = 'No sound yet. Upload one below.'; return; }
    if (!response.ok) throw new Error(await response.text());
    const blob = await response.blob();
    if (playbackURL) URL.revokeObjectURL(playbackURL);
    playbackURL = URL.createObjectURL(blob);
    player.src = playbackURL;
    saved.textContent = 'Press play to hear what the button says.';
    const name = await fetch('/name', {cache: 'no-store'});
    current.textContent = 'Current sound: ' + (name.ok ? await name.text() : 'My sound');
  } catch (e) { saved.textContent = 'Could not load the sound: ' + e.message; }
}

const OfflineContext = window.OfflineAudioContext || window.webkitOfflineAudioContext;
const LiveContext = window.AudioContext || window.webkitAudioContext;
const MAX_CAPTURE_SECONDS = 20; // fallback stops listening after this, even with no speech found
const FORCE_PLAY = location.search.includes('play'); // open /?play to test the fallback on Android
let liveContext;

// iOS only lets audio start from a tap, so unlock it when the picker is tapped.
function unlockAudio() {
  if (!liveContext && LiveContext) liveContext = new LiveContext();
  if (liveContext) liveContext.resume();
}

// iOS may refuse to start playback outside a tap: ask for one.
function tapToPlay(video) {
  return new Promise((resolve, reject) => {
    const b = document.createElement('label');
    b.className = 'pick';
    b.textContent = 'Tap to finish uploading';
    b.onclick = () => { b.remove(); liveContext.resume(); video.play().then(resolve, reject); };
    status.replaceChildren(b);
  });
}

// Fallback for files decodeAudioData can't read (iPhone .mov videos, WebKit bug 228971).
// Plays the file silently through Web Audio and records what comes out, in real time.
async function captureByPlaying(file) {
  if (!liveContext) throw new Error('this browser cannot convert audio');
  const ctx = liveContext;
  await ctx.resume();
  const url = URL.createObjectURL(file);
  const video = document.createElement('video');
  video.playsInline = true;
  video.src = url;
  const source = ctx.createMediaElementSource(video);
  const tap = ctx.createScriptProcessor(4096, 1, 1); // 1 input channel: stereo is mixed down
  const rate = ctx.sampleRate;
  const chunks = [];
  let total = 0, firstLoud = -1;
  try {
    await new Promise((resolve, reject) => {
      tap.onaudioprocess = e => {
        e.outputBuffer.getChannelData(0).fill(0); // keep the speaker quiet
        if (video.paused) return;
        const input = new Float32Array(e.inputBuffer.getChannelData(0));
        chunks.push(input);
        if (firstLoud < 0) {
          const i = input.findIndex(x => Math.abs(x) > SILENCE);
          if (i >= 0) firstLoud = total + i;
        }
        total += input.length;
        const enoughSpeech = firstLoud >= 0 && total - firstLoud >= rate * (MAX_SECONDS + 0.2);
        if (enoughSpeech || total >= rate * MAX_CAPTURE_SECONDS) resolve();
      };
      video.onended = resolve;
      video.onerror = () => reject(new Error('could not play that file'));
      video.onplaying = () => {
        status.textContent = 'Uploading...';
        setTimeout(resolve, (MAX_CAPTURE_SECONDS + 2) * 1000); // in case playback stalls
      };
      source.connect(tap);
      tap.connect(ctx.destination);
      video.play().catch(() => tapToPlay(video)).catch(reject);
    });
  } finally {
    video.pause();
    tap.onaudioprocess = null;
    source.disconnect();
    tap.disconnect();
    URL.revokeObjectURL(url);
  }
  if (!total) throw new Error('no sound found');
  // Resample from the phone's rate (44.1/48 kHz) to 16 kHz.
  const captured = ctx.createBuffer(1, total, rate);
  let offset = 0;
  for (const c of chunks) { captured.copyToChannel(c, 0, offset); offset += c.length; }
  const offline = new OfflineContext(1, Math.ceil(total * RATE / rate), RATE);
  const replay = offline.createBufferSource();
  replay.buffer = captured;
  replay.connect(offline.destination);
  replay.start();
  return offline.startRendering();
}

// Upload as soon as a file is picked: one less button to find.
async function upload(file, name) {
  if (file.size > MAX_FILE_MB * 1024 * 1024) { status.textContent = 'That file is too big. Try a shorter video.'; return; }
  sendButton.disabled = true;
  try {
    status.textContent = 'Uploading...';
    if (!OfflineContext) throw new Error('this browser cannot convert audio');
    // decodeAudioData resamples to the context's sample rate.
    const context = new OfflineContext(1, RATE, RATE);
    let decoded;
    try {
      if (FORCE_PLAY) throw new Error('testing fallback');
      decoded = await context.decodeAudioData(await file.arrayBuffer());
    } catch (e) {
      decoded = await captureByPlaying(file);
    }
    const {wav, trimmed} = encodeWav(decoded);
    const form = new FormData();
    form.append('name', name); // before the file, so the server has it when the upload ends
    form.append('audio', wav, 'voice.wav');
    const response = await fetch('/upload', {method: 'POST', body: form});
    const message = await response.text();
    if (!response.ok) throw new Error(message);
    confirmForm.hidden = true;
    chosenFile = null;
    status.textContent = 'Done! The button has its new sound.' +
      (trimmed ? ' (Shortened to 5 seconds.)' : '') + ' Tap Finish below when you are happy with it.';
    await fetchSaved();
  } catch (e) { status.textContent = 'That did not work: ' + e.message + '. Try another file.'; }
  finally { sendButton.disabled = false; }
}

// Picking a file only stages it: the parent names it, then taps Upload.
for (const input of fileInputs) {
  input.onchange = () => {
    chosenFile = input.files[0];
    input.value = ''; // so picking the same file again still fires change
    if (!chosenFile) return;
    nameInput.value = '';
    status.textContent = '';
    confirmForm.hidden = false;
    nameInput.focus();
  };
}
confirmForm.onsubmit = e => {
  e.preventDefault();
  if (!chosenFile || sendButton.disabled) return;
  unlockAudio(); // this tap is what lets iPhones play the video for the fallback
  upload(chosenFile, nameInput.value.trim() || 'My sound');
};
fetchSaved();

</script>
</body>
</html>
)HTML";

// Name is display-only (page shows it with textContent), so just trim and cap it.
void saveName(String name)
{
  name.trim();
  if (name.length() > MAX_NAME_BYTES)
    name = name.substring(0, MAX_NAME_BYTES); // ponytail: may split a multi-byte char past 40 emoji; browser maxlength prevents that in practice
  if (!name.length())
    name = DEFAULT_NAME;
  File f = LittleFS.open(NAME_FILE, "w");
  if (!f || f.print(name) != name.length())
    Serial.println("Could not save clip name");
  if (f)
    f.close();
}

void startWifi()
{
  WiFi.mode(WIFI_AP);
  if (!WiFi.softAP(SSID, PASSWORD))
    Serial.println("Could not start Wi-Fi AP");
  dns.start(53, "*", WiFi.softAPIP());
  Serial.print("Button Wi-Fi on: http://");
  Serial.println(WiFi.softAPIP());
}

void stopWifi()
{
  dns.stop();
  WiFi.softAPdisconnect(true);
  WiFi.mode(WIFI_OFF);
  Serial.println("Button Wi-Fi paused");
}

void handleFinish()
{
  server.send(200, "text/plain", "Bye");
  wifiOffAt = millis() + 1500; // after the reply has gone out
}

// Phones check for internet on joining; failing makes them show a "sign in" pop-up, which
// can't record or pick files. So pass the check: the parent opens the page with code 2 instead.
bool answerInternetCheck()
{
  String uri = server.uri();
  if (uri.endsWith("/generate_204") || uri.endsWith("/gen_204")) // Android
  {
    server.send(204);
    return true;
  }
  if (uri.endsWith("hotspot-detect.html") || server.hostHeader() == "captive.apple.com") // iPhone
  {
    server.send(200, "text/html", "<HTML><HEAD><TITLE>Success</TITLE></HEAD><BODY>Success</BODY></HTML>");
    return true;
  }
  return false;
}

// Any other address goes to the page, in case someone types something else.
void handleNotFound()
{
  if (answerInternetCheck())
    return;
  server.sendHeader("Location", "http://" + WiFi.softAPIP().toString() + "/");
  server.send(302, "text/plain", "");
}

void failUpload(const char *reason)
{
  uploadOK = false;
  uploadError = reason;
  if (incoming)
    incoming.close();
  LittleFS.remove(TEMP);
}

void handleUploadChunk()
{
  HTTPUpload &u = server.upload();
  switch (u.status)
  {
  case UPLOAD_FILE_START:
    uploadOK = false;
    uploadError = "Upload incomplete";
    received = 0;
    if (incoming)
      incoming.close();
    LittleFS.remove(TEMP);
    incoming = LittleFS.open(TEMP, "w");
    if (!incoming)
      uploadError = "Cannot open temporary file";
    break;
  case UPLOAD_FILE_WRITE:
    if (!incoming)
      break;
    if (u.currentSize > MAX_BYTES - received)
    {
      failUpload("Recording exceeds five-second WAV limit");
      break;
    }
    if (incoming.write(u.buf, u.currentSize) != u.currentSize)
    {
      failUpload("Flash write failed");
      break;
    }
    received += u.currentSize;
    break;
  case UPLOAD_FILE_END:
    if (!incoming)
      break;
    incoming.close();
    // The browser writes a canonical 44-byte PCM WAV header.
    {
      File check = LittleFS.open(TEMP, "r");
      uint8_t header[44];
      bool valid = check && received >= 46 && check.size() == received &&
                   check.read(header, sizeof(header)) == sizeof(header) &&
                   memcmp(header, "RIFF", 4) == 0 && memcmp(header + 8, "WAVE", 4) == 0 &&
                   memcmp(header + 36, "data", 4) == 0;
      if (check)
        check.close();
      if (!valid)
      {
        failUpload("Invalid WAV file");
        break;
      }
    }
    if (!LittleFS.rename(TEMP, AUDIO))
    {
      failUpload("Could not save recording");
      break;
    }
    uploadOK = true;
    Serial.printf("Saved %u bytes to %s\n", (unsigned)received, AUDIO);
    break;
  case UPLOAD_FILE_ABORTED:
    failUpload("Upload aborted");
    break;
  }
}

// Pressing again mid-sound starts it over.
void playSound()
{
  M5.Speaker.stop(); // before overwriting the buffer the player is reading
  File file = LittleFS.open(AUDIO, "r");
  if (!file)
  {
    Serial.println("No recording to play");
    return;
  }
  size_t len = file.read(sound, MAX_BYTES);
  file.close();
  if (!M5.Speaker.playWav(sound, len))
    Serial.println("Could not play recording");
}

void setup()
{
  Serial.begin(115200);
  auto cfg = M5.config();
  cfg.fallback_board = m5::board_t::board_M5AtomVoiceS3R; // only used if auto-detect fails
  M5.begin(cfg);
  Serial.printf("Board id: %d (VoiceS3R = %d)\n", (int)M5.getBoard(), (int)m5::board_t::board_M5AtomVoiceS3R);
  M5.Speaker.setVolume(VOLUME);
  sound = (uint8_t *)ps_malloc(MAX_BYTES);
  if (!sound)
    Serial.println("PSRAM allocation failed; playback disabled");
  // Proof of concept: formats the filesystem if mounting fails.
  if (!LittleFS.begin(true))
  {
    Serial.println("LittleFS mount failed");
    return;
  }
  LittleFS.remove(TEMP);
  Serial.printf("LittleFS: %u bytes free\n", (unsigned)(LittleFS.totalBytes() - LittleFS.usedBytes()));
  startWifi();
  server.on("/finish", HTTP_POST, handleFinish);
  server.on("/", HTTP_GET, []()
            { server.send_P(200, "text/html", PAGE); });
  server.on("/upload", HTTP_POST, []()
            {
        if (uploadOK) {
            saveName(server.arg("name"));
            server.send(200, "text/plain", "Saved " + String(received) + " bytes on ESP32.");
        }
        else server.send(400, "text/plain", uploadError.length() ? uploadError : "No audio received");
        uploadOK = false; }, handleUploadChunk);
  server.on("/name", HTTP_GET, []()
            {
        File file = LittleFS.open(NAME_FILE, "r");
        if (!file) { server.send(404, "text/plain", "No name"); return; }
        server.streamFile(file, "text/plain; charset=utf-8");
        file.close(); });
  server.on("/audio", HTTP_GET, []()
            {
        File file = LittleFS.open(AUDIO, "r");
        if (!file) { server.send(404, "text/plain", "No recording"); return; }
        server.sendHeader("Cache-Control", "no-store");
        server.streamFile(file, "audio/wav");
        file.close(); });
  server.onNotFound(handleNotFound);
  server.begin();
}

void loop()
{
  M5.update(); // reads and debounces the button
  if (M5.BtnA.wasPressed() && sound)
    playSound();
  dns.processNextRequest();
  server.handleClient();
  if (wifiOffAt && (int32_t)(millis() - wifiOffAt) >= 0)
  {
    wifiOffAt = 0;
    stopWifi();
    wifiBackAt = millis() + WIFI_PAUSE_MS;
  }
  if (wifiBackAt && (int32_t)(millis() - wifiBackAt) >= 0)
  {
    wifiBackAt = 0;
    startWifi();
  }
  delay(2);
}
