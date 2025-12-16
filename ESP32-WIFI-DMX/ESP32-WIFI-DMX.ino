/*
 * ESP32-WROOM-32 + módulo RS485<->TTL (VCC, GND, TX, RX) + WiFi AP -> DMX
 *
 * Conexiones:
 *   ESP32 5V      -> VCC módulo RS485/TTL
 *   ESP32 GND     -> GND módulo RS485/TTL
 *   ESP32 GPIO17  -> RX módulo RS485/TTL   (este es el TX DMX)
 *   TX módulo     -> NO CONECTAR (solo enviamos)
 *
 *   A/B módulo RS485 -> línea DMX hacia las luces
 *
 * WiFi AP:
 *   SSID: DMX_ESP32
 *   PASS: 12345678
 *   IP:   192.168.4.1
 *
 * Canales DMX:
 *   Grupo 1 (rueda/fader izquierda):  R=1, G=2, B=3
 *   Grupo 2 (rueda/fader derecha):    R=4, G=5, B=6
 */

#include <WiFi.h>
#include <WebServer.h>
#include <HardwareSerial.h>

// ===== Config WiFi AP =====
const char* AP_SSID     = "DMX_ESP32";
const char* AP_PASSWORD = "12345678";

// Servidor HTTP
WebServer server(80);

// ===== DMX / UART2 =====
HardwareSerial DMXSerial(2);

// Pines UART2 para DMX
const int DMX_TX_PIN = 17;   // GPIO17 -> RX del módulo RS485/TTL
const int DMX_RX_PIN = 16;   // No se usa físicamente, pero se lo pasamos al begin()

// Cantidad de canales DMX
const int DMX_CHANNELS = 512;
// dmxData[0] = Start Code (0), [1..512] canales reales
uint8_t dmxData[DMX_CHANNELS + 1];

// Mapeo de canales para los dos grupos RGB
const int GROUP1_R_CH = 1;
const int GROUP1_G_CH = 2;
const int GROUP1_B_CH = 3;

const int GROUP2_R_CH = 4;
const int GROUP2_G_CH = 5;
const int GROUP2_B_CH = 6;

// Velocidad de refresco (~33 fps)
const unsigned long DMX_FRAME_INTERVAL_MS = 30;
unsigned long lastDMXFrameMillis = 0;

// ===== HTML con tu interfaz + JS tiempo real =====
const char MAIN_page[] PROGMEM = R"HTML(
<!DOCTYPE html>
<html lang="es">
<head>
  <meta charset="UTF-8" />
  <meta name="viewport"
        content="width=device-width, height=device-height,
                 user-scalable=no, initial-scale=1.0, maximum-scale=1.0">
  <title>DMX Color Controller</title>
  <style>
    html, body {
      margin: 0;
      padding: 0;
      background-color: #000; /* Fondo negro */
      width: 100vw;
      height: 100vh;
      overflow: hidden;       /* Evitar scroll accidental */
    }

    .container {
      display: flex;
      flex-direction: row;
      justify-content: space-between;
      align-items: center;
      width: 100%;
      height: 100%;
    }

    .fader {
      width: 30px;
      height: 100%;
      background: linear-gradient(to top, #000, #fff);
      touch-action: none;
      cursor: pointer;
    }

    .color-wheel {
      border: none;
      outline: none;
      touch-action: none;
      cursor: crosshair;
      margin: 0 10px;
    }

    .info {
      position: fixed;
      bottom: 5px;
      left: 50%;
      transform: translateX(-50%);
      color: #888;
      font-family: sans-serif;
      font-size: 12px;
      text-align: center;
      pointer-events: none;
    }
  </style>
</head>
<body>
<div class="container">
  <!-- Fader izquierdo -->
  <div id="faderLeft" class="fader"></div>

  <!-- Rueda cromática izquierda -->
  <canvas id="colorWheelLeft" class="color-wheel" width="250" height="250"></canvas>

  <!-- Rueda cromática derecha -->
  <canvas id="colorWheelRight" class="color-wheel" width="250" height="250"></canvas>

  <!-- Fader derecho -->
  <div id="faderRight" class="fader"></div>
</div>

<div class="info">
  Grupo 1 (izq): canales DMX 1-3 · Grupo 2 (der): canales DMX 4-6
</div>

<script>
  /************************************************************
   *                 Estado para DMX en tiempo real           *
   ************************************************************/

  // Estado lógico de los dos grupos
  const controllerState = {
    left:  { h: 0, s: 0, brightness: 0.5 },
    right: { h: 0, s: 0, brightness: 0.5 }
  };

  // Throttle para no spamear al ESP32 con demasiadas requests
  let dmxUpdateTimeout = null;

  function scheduleDMXUpdate() {
    if (dmxUpdateTimeout !== null) return;
    dmxUpdateTimeout = setTimeout(() => {
      dmxUpdateTimeout = null;
      sendDMXUpdate();
    }, 30); // ~33 fps aprox
  }

  /**
   * Convierte HSL (0..1) a RGB (0..255).
   */
  function hslToRgb(h, s, l) {
    let r, g, b;
    if (s === 0) {
      r = g = b = l;
    } else {
      const hue2rgb = (p, q, t) => {
        if (t < 0) t += 1;
        if (t > 1) t -= 1;
        if (t < 1/6) return p + (q - p) * 6 * t;
        if (t < 1/2) return q;
        if (t < 2/3) return p + (q - p) * (2/3 - t) * 6;
        return p;
      };
      const q = (l < 0.5) ? (l * (1 + s)) : (l + s - l * s);
      const p = 2 * l - q;
      r = hue2rgb(p, q, h + 1/3);
      g = hue2rgb(p, q, h);
      b = hue2rgb(p, q, h - 1/3);
    }
    return [r * 255, g * 255, b * 255];
  }

  /**
   * Envía al ESP32 los colores actuales de ambos grupos.
   */
  function sendDMXUpdate() {
    function computeRGB(cs) {
      // Color base a partir de H, S y L fijo 0.5 (rueda clásica)
      const [rBase, gBase, bBase] = hslToRgb(cs.h, cs.s, 0.5);
      const br = cs.brightness;
      return {
        r: Math.round(rBase * br),
        g: Math.round(gBase * br),
        b: Math.round(bBase * br)
      };
    }

    const leftRGB  = computeRGB(controllerState.left);
    const rightRGB = computeRGB(controllerState.right);

    const params = new URLSearchParams({
      l_r: leftRGB.r,
      l_g: leftRGB.g,
      l_b: leftRGB.b,
      r_r: rightRGB.r,
      r_g: rightRGB.g,
      r_b: rightRGB.b
    });

    fetch('/setrgb?' + params.toString())
      .catch(err => {
        console.error('Error enviando DMX:', err);
      });
  }

  /************************************************************
   *                 1) Rueda cromática base                  *
   ************************************************************/

  function createColorWheelBaseData(ctx, size) {
    const radius = size / 2;
    const imageData = ctx.createImageData(size, size);

    for (let y = 0; y < size; y++) {
      for (let x = 0; x < size; x++) {
        const dx = x - radius;
        const dy = y - radius;
        const dist = Math.sqrt(dx*dx + dy*dy);

        if (dist <= radius) {
          const angle = Math.atan2(dy, dx);
          const hue   = (angle * 180 / Math.PI + 360) % 360;
          const sat   = dist / radius;
          const [r, g, b] = hslToRgb(hue / 360, sat, 0.5);
          const idx = (y * size + x) * 4;
          imageData.data[idx + 0] = r;
          imageData.data[idx + 1] = g;
          imageData.data[idx + 2] = b;
          imageData.data[idx + 3] = 255;
        }
      }
    }
    return imageData;
  }

  function createOverlayImageData(ctx, size, brightness, overlayScale = 0.5) {
    const radius = size / 2;
    const overlayRadius = radius * overlayScale;
    const imageData = ctx.createImageData(size, size);

    for (let y = 0; y < size; y++) {
      for (let x = 0; x < size; x++) {
        const dx = x - radius;
        const dy = y - radius;
        const dist = Math.sqrt(dx*dx + dy*dy);

        if (dist <= overlayRadius) {
          const alphaFactor = 1 - (dist / overlayRadius);
          const gray = brightness * 255;
          const idx  = (y * size + x) * 4;

          imageData.data[idx + 0] = gray;
          imageData.data[idx + 1] = gray;
          imageData.data[idx + 2] = gray;
          imageData.data[idx + 3] = alphaFactor * 255;
        }
      }
    }
    return imageData;
  }

  function mergeBaseAndOverlay(baseData, overlayData) {
    const width  = baseData.width;
    const height = baseData.height;
    const finalData = new ImageData(width, height);

    for (let i = 0; i < baseData.data.length; i += 4) {
      const rb = baseData.data[i + 0];
      const gb = baseData.data[i + 1];
      const bb = baseData.data[i + 2];

      const ro = overlayData.data[i + 0];
      const go = overlayData.data[i + 1];
      const bo = overlayData.data[i + 2];
      const ao = overlayData.data[i + 3];

      const alpha = ao / 255;
      const rf = (1 - alpha) * rb + alpha * ro;
      const gf = (1 - alpha) * gb + alpha * go;
      const bf = (1 - alpha) * bb + alpha * bo;

      finalData.data[i + 0] = rf;
      finalData.data[i + 1] = gf;
      finalData.data[i + 2] = bf;
      finalData.data[i + 3] = 255;
    }
    return finalData;
  }

  function drawWheelAndOverlay(ctx, baseData, overlayData, markerPos) {
    const finalImage = mergeBaseAndOverlay(baseData, overlayData);
    ctx.putImageData(finalImage, 0, 0);

    if (markerPos) {
      ctx.beginPath();
      ctx.arc(markerPos.x, markerPos.y, 6, 0, 2 * Math.PI);
      ctx.lineWidth = 2;
      ctx.strokeStyle = '#FFF';
      ctx.stroke();
    }
  }

  /************************************************************
   *                 2) Gestión de cada rueda                *
   ************************************************************/

  // wheels[canvasId] = { ctx, size, markerPos, baseData, overlayData, brightness, side }
  const wheels = {};

  function initColorWheel(canvasId, initialBrightness, sideName) {
    const canvas = document.getElementById(canvasId);
    const ctx = canvas.getContext('2d');
    const size = canvas.width;

    const baseData = createColorWheelBaseData(ctx, size);
    const overlayData = createOverlayImageData(ctx, size, initialBrightness, 0.8);

    let markerPos = null;

    wheels[canvasId] = {
      ctx,
      size,
      markerPos,
      baseData,
      overlayData,
      brightness: initialBrightness,
      side: sideName
    };

    // Sin color aún: H=0, S=0, brillo inicial
    controllerState[sideName].h = 0;
    controllerState[sideName].s = 0;
    controllerState[sideName].brightness = initialBrightness;

    drawWheelAndOverlay(ctx, baseData, overlayData, markerPos);

    function handleInteraction(clientX, clientY) {
      const rect = canvas.getBoundingClientRect();
      const x = clientX - rect.left;
      const y = clientY - rect.top;

      const radius = size / 2;
      const dx = x - radius;
      const dy = y - radius;
      const dist = Math.sqrt(dx*dx + dy*dy);

      if (dist <= radius) {
        wheels[canvasId].markerPos = { x, y };

        // Calcular hue/sat desde posición
        const angle = Math.atan2(dy, dx);
        const hueDeg = (angle * 180 / Math.PI + 360) % 360;
        let sat = dist / radius;
        if (sat < 0) sat = 0;
        if (sat > 1) sat = 1;

        controllerState[sideName].h = hueDeg / 360;
        controllerState[sideName].s = sat;

        scheduleDMXUpdate();
      }

      drawWheelAndOverlay(
        ctx,
        wheels[canvasId].baseData,
        wheels[canvasId].overlayData,
        wheels[canvasId].markerPos
      );
    }

    // Touch
    canvas.addEventListener('touchstart', (evt) => {
      evt.preventDefault();
      for (let t of evt.touches) {
        if (t.target === canvas) handleInteraction(t.clientX, t.clientY);
      }
    }, {passive: false});
    canvas.addEventListener('touchmove', (evt) => {
      evt.preventDefault();
      for (let t of evt.touches) {
        if (t.target === canvas) handleInteraction(t.clientX, t.clientY);
      }
    }, {passive: false});

    // Mouse
    canvas.addEventListener('mousedown', (evt) => {
      evt.preventDefault();
      handleInteraction(evt.clientX, evt.clientY);
      const moveHandler = (mvEvt) => {
        handleInteraction(mvEvt.clientX, mvEvt.clientY);
      };
      const upHandler = () => {
        document.removeEventListener('mousemove', moveHandler);
        document.removeEventListener('mouseup', upHandler);
      };
      document.addEventListener('mousemove', moveHandler);
      document.addEventListener('mouseup', upHandler);
    });
  }

  function updateOverlayBrightness(canvasId, newBrightness) {
    const wheel = wheels[canvasId];
    if (!wheel) return;

    wheel.overlayData = createOverlayImageData(
      wheel.ctx,
      wheel.size,
      newBrightness,
      0.8
    );
    wheel.brightness = newBrightness;

    controllerState[wheel.side].brightness = newBrightness;

    drawWheelAndOverlay(
      wheel.ctx,
      wheel.baseData,
      wheel.overlayData,
      wheel.markerPos
    );

    scheduleDMXUpdate();
  }

  /************************************************************
   *                 3) Gestión de Faders                    *
   ************************************************************/

  function initFader(faderId, onChangeCallback) {
    const fader = document.getElementById(faderId);

    function handleFaderInteraction(clientX, clientY) {
      const rect = fader.getBoundingClientRect();
      let yRel = (clientY - rect.top) / rect.height;
      let brightness = 1 - yRel;
      if (brightness < 0) brightness = 0;
      if (brightness > 1) brightness = 1;
      onChangeCallback(brightness);
    }

    // Touch
    fader.addEventListener('touchstart', (evt) => {
      evt.preventDefault();
      for (let t of evt.touches) {
        if (t.target === fader) handleFaderInteraction(t.clientX, t.clientY);
      }
    }, {passive: false});
    fader.addEventListener('touchmove', (evt) => {
      evt.preventDefault();
      for (let t of evt.touches) {
        if (t.target === fader) handleFaderInteraction(t.clientX, t.clientY);
      }
    }, {passive: false});

    // Mouse
    fader.addEventListener('mousedown', (evt) => {
      evt.preventDefault();
      handleFaderInteraction(evt.clientX, evt.clientY);
      const moveHandler = (mvEvt) => {
        handleFaderInteraction(mvEvt.clientX, mvEvt.clientY);
      };
      const upHandler = () => {
        document.removeEventListener('mousemove', moveHandler);
        document.removeEventListener('mouseup', upHandler);
      };
      document.addEventListener('mousemove', moveHandler);
      document.addEventListener('mouseup', upHandler);
    });
  }

  /************************************************************
   *                 4) Inicialización                       *
   ************************************************************/

  // Fader izquierdo => brillo grupo izquierdo (rueda izquierda)
  initFader('faderLeft', (val) => {
    updateOverlayBrightness('colorWheelLeft', val);
  });

  // Fader derecho => brillo grupo derecho (rueda derecha)
  initFader('faderRight', (val) => {
    updateOverlayBrightness('colorWheelRight', val);
  });

  // Inicializar las dos ruedas
  initColorWheel('colorWheelLeft', 0.5, 'left');
  initColorWheel('colorWheelRight', 0.5, 'right');

  // Enviar un frame inicial (todo a negro)
  scheduleDMXUpdate();
</script>
</body>
</html>
)HTML";

// ===== Handlers HTTP =====
void handleRoot() {
  server.send_P(200, "text/html", MAIN_page);
}

// Handler viejo /set -> lo dejo por si quieres debug
void handleSet() {
  if (!server.hasArg("ch") || !server.hasArg("val")) {
    server.send(400, "text/plain", "Faltan parametros: uso /set?ch=1&val=255");
    return;
  }

  int ch  = server.arg("ch").toInt();
  int val = server.arg("val").toInt();

  if (ch < 1) ch = 1;
  if (ch > DMX_CHANNELS) ch = DMX_CHANNELS;
  if (val < 0)   val = 0;
  if (val > 255) val = 255;

  dmxData[ch] = (uint8_t)val;

  Serial.printf("[/set] DMX: canal %d = %d\n", ch, val);
  server.send(200, "text/plain", "OK");
}

// Nuevo handler: /setrgb?l_r=...&l_g=...&l_b=...&r_r=...&r_g=...&r_b=...
void handleSetRGB() {
  auto getVal = [](const String &name) -> int {
    if (!server.hasArg(name)) return 0;
    int v = server.arg(name).toInt();
    if (v < 0) v = 0;
    if (v > 255) v = 255;
    return v;
  };

  int l_r = getVal("l_r");
  int l_g = getVal("l_g");
  int l_b = getVal("l_b");
  int r_r = getVal("r_r");
  int r_g = getVal("r_g");
  int r_b = getVal("r_b");

  dmxData[GROUP1_R_CH] = (uint8_t)l_r;
  dmxData[GROUP1_G_CH] = (uint8_t)l_g;
  dmxData[GROUP1_B_CH] = (uint8_t)l_b;

  dmxData[GROUP2_R_CH] = (uint8_t)r_r;
  dmxData[GROUP2_G_CH] = (uint8_t)r_g;
  dmxData[GROUP2_B_CH] = (uint8_t)r_b;

  Serial.printf("GRUPO1 RGB = (%3d, %3d, %3d) | GRUPO2 RGB = (%3d, %3d, %3d)\n",
                l_r, l_g, l_b, r_r, r_g, r_b);

  server.send(200, "application/json", "{\"ok\":true}");
}

void handleNotFound() {
  server.send(404, "text/plain", "404 Not Found");
}

// ===== Envío DMX =====
void sendDMXFrame() {
  DMXSerial.end();

  pinMode(DMX_TX_PIN, OUTPUT);

  // BREAK
  digitalWrite(DMX_TX_PIN, LOW);
  delayMicroseconds(110);

  // Mark After Break
  digitalWrite(DMX_TX_PIN, HIGH);
  delayMicroseconds(12);

  // UART2 en 250000 8N2
  DMXSerial.begin(250000, SERIAL_8N2, DMX_RX_PIN, DMX_TX_PIN);

  DMXSerial.write(dmxData, DMX_CHANNELS + 1);
  DMXSerial.flush();
}

// ===== Setup / Loop =====
void setup() {
  Serial.begin(115200);
  delay(1000);

  Serial.println();
  Serial.println("===== ESP32 DMX WiFi AP (Tiempo Real) =====");

  // Inicializar array DMX
  dmxData[0] = 0; // Start Code
  for (int i = 1; i <= DMX_CHANNELS; i++) {
    dmxData[i] = 0;
  }

  WiFi.mode(WIFI_AP);
  bool apStarted = WiFi.softAP(AP_SSID, AP_PASSWORD);
  if (apStarted) {
    Serial.print("AP iniciado. SSID: ");
    Serial.println(AP_SSID);
    Serial.print("IP AP: ");
    Serial.println(WiFi.softAPIP());
  } else {
    Serial.println("Error iniciando AP!");
  }

  server.on("/", handleRoot);
  server.on("/set", handleSet);
  server.on("/setrgb", handleSetRGB);
  server.onNotFound(handleNotFound);
  server.begin();
  Serial.println("Servidor HTTP iniciado.");

  DMXSerial.begin(250000, SERIAL_8N2, DMX_RX_PIN, DMX_TX_PIN);
  lastDMXFrameMillis = millis();
}

void loop() {
  server.handleClient();

  unsigned long now = millis();
  if (now - lastDMXFrameMillis >= DMX_FRAME_INTERVAL_MS) {
    lastDMXFrameMillis = now;
    sendDMXFrame();
  }
}
