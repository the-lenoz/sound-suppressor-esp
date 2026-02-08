/*
 * ESP8266 Active Noise Cancellation
 * PCM1808 (ADC) -> ESP8266 -> PCM5102A (DAC)
 *
 * Подключение:
 * PCM1808:
 *   SCK  -> GPIO15 (I2S BCK)
 *   LRCK -> GPIO2  (I2S WS)
 *   DATA -> GPIO12 (I2S DIN)
 *
 * PCM5102A:
 *   BCK  -> GPIO15 (I2S BCK)
 *   LRCK -> GPIO2  (I2S WS)
 *   DIN  -> GPIO3  (I2S DOUT / RXD0)
 *   SCK  -> 3.3V через резистор (или к MCLK если нужен)
 */

#include <ESP8266WiFi.h>
#include <ESP8266WebServer.h>
#include <ArduinoJson.h>
#include <LittleFS.h>
#include <i2s.h>
#include <i2s_reg.h>

// Конфигурация WiFi
const char* ssid = "ANC_ESP8266";
const char* password = "12345678";

// Web сервер
ESP8266WebServer server(80);

// Параметры активного шумоподавления
struct ANCConfig {
  float delayUs;           // Задержка в микросекундах
  float distance;          // Расстояние в метрах
  float speedOfSound;      // Скорость звука м/с (по умолчанию 343)
  bool enabled;            // Включен ли ANC
  float inversionGain;     // Коэффициент усиления инверсии (0.0-2.0)
  uint32_t sampleRate;     // Частота дискретизации
} ancConfig;

// Аудио буферы
#define BUFFER_SIZE 512
#define MAX_DELAY_SAMPLES 8192

int16_t inputBuffer[BUFFER_SIZE];
int16_t outputBuffer[BUFFER_SIZE];
int16_t delayBuffer[MAX_DELAY_SAMPLES];
uint32_t delayWritePos = 0;
uint32_t delaySamples = 0;

// Инициализация I2S
void setupI2S() {
  // Настройка I2S для ESP8266
  // Частота дискретизации по умолчанию 44100 Hz

  i2s_begin();
  i2s_set_rate(ancConfig.sampleRate);

  // ESP8266 имеет ограничения на одновременную работу RX и TX
  // Используем режим RX для PCM1808
  i2s_rx_begin();
}

// Обработка активного шумоподавления
void processANC(int16_t* input, int16_t* output, uint32_t samples) {
  if (!ancConfig.enabled) {
    // Если ANC выключен, просто копируем вход на выход
    memcpy(output, input, samples * sizeof(int16_t));
    return;
  }

  for (uint32_t i = 0; i < samples; i++) {
    // Записываем входной сигнал в буфер задержки
    delayBuffer[delayWritePos] = input[i];

    // Читаем сигнал с задержкой
    uint32_t readPos = (delayWritePos + MAX_DELAY_SAMPLES - delaySamples) % MAX_DELAY_SAMPLES;
    int16_t delayedSample = delayBuffer[readPos];

    // Инвертируем фазу (активное шумоподавление)
    int32_t inverted = -(int32_t)delayedSample;

    // Применяем коэффициент усиления
    inverted = (int32_t)(inverted * ancConfig.inversionGain);

    // Ограничиваем значение
    if (inverted > 32767) inverted = 32767;
    if (inverted < -32768) inverted = -32768;

    output[i] = (int16_t)inverted;

    // Обновляем позицию записи
    delayWritePos = (delayWritePos + 1) % MAX_DELAY_SAMPLES;
  }
}

// Обновление задержки на основе расстояния
void updateDelayFromDistance() {
  // Расчет времени прохождения звука: time = distance / speed
  ancConfig.delayUs = (ancConfig.distance / ancConfig.speedOfSound) * 1000000.0;

  // Конвертация в сэмплы
  delaySamples = (uint32_t)((ancConfig.delayUs / 1000000.0) * ancConfig.sampleRate);

  if (delaySamples >= MAX_DELAY_SAMPLES) {
    delaySamples = MAX_DELAY_SAMPLES - 1;
  }
}

// Обновление задержки на основе микросекунд
void updateDelayFromMicroseconds() {
  // Конвертация в сэмплы
  delaySamples = (uint32_t)((ancConfig.delayUs / 1000000.0) * ancConfig.sampleRate);

  if (delaySamples >= MAX_DELAY_SAMPLES) {
    delaySamples = MAX_DELAY_SAMPLES - 1;
  }

  // Обратный расчет расстояния
  ancConfig.distance = (ancConfig.delayUs / 1000000.0) * ancConfig.speedOfSound;
}

// Загрузка конфигурации
void loadConfig() {
  if (LittleFS.exists("/config.json")) {
    File file = LittleFS.open("/config.json", "r");
    if (file) {
      StaticJsonDocument<512> doc;
      DeserializationError error = deserializeJson(doc, file);
      file.close();

      if (!error) {
        ancConfig.delayUs = doc["delayUs"] | 1000.0;
        ancConfig.distance = doc["distance"] | 0.343;
        ancConfig.speedOfSound = doc["speedOfSound"] | 343.0;
        ancConfig.enabled = doc["enabled"] | false;
        ancConfig.inversionGain = doc["inversionGain"] | 1.0;
        ancConfig.sampleRate = doc["sampleRate"] | 44100;
        return;
      }
    }
  }

  // Значения по умолчанию
  ancConfig.delayUs = 1000.0;
  ancConfig.distance = 0.343;
  ancConfig.speedOfSound = 343.0;
  ancConfig.enabled = false;
  ancConfig.inversionGain = 1.0;
  ancConfig.sampleRate = 44100;
}

// Сохранение конфигурации
void saveConfig() {
  StaticJsonDocument<512> doc;

  doc["delayUs"] = ancConfig.delayUs;
  doc["distance"] = ancConfig.distance;
  doc["speedOfSound"] = ancConfig.speedOfSound;
  doc["enabled"] = ancConfig.enabled;
  doc["inversionGain"] = ancConfig.inversionGain;
  doc["sampleRate"] = ancConfig.sampleRate;

  File file = LittleFS.open("/config.json", "w");
  if (file) {
    serializeJson(doc, file);
    file.close();
  }
}

// Обработчики HTTP запросов
void handleRoot() {
  String html = R"rawliteral(
<!DOCTYPE html>
<html>
<head>
    <meta charset="UTF-8">
    <meta name="viewport" content="width=device-width, initial-scale=1.0">
    <title>ESP8266 Active Noise Cancellation</title>
    <style>
        body {
            font-family: Arial, sans-serif;
            max-width: 800px;
            margin: 0 auto;
            padding: 20px;
            background: #f0f0f0;
        }
        .container {
            background: white;
            border-radius: 10px;
            padding: 20px;
            box-shadow: 0 2px 10px rgba(0,0,0,0.1);
        }
        h1 {
            color: #333;
            text-align: center;
        }
        .control-group {
            margin: 20px 0;
            padding: 15px;
            background: #f9f9f9;
            border-radius: 5px;
        }
        label {
            display: block;
            margin-bottom: 5px;
            font-weight: bold;
            color: #555;
        }
        input[type="number"], input[type="range"] {
            width: 100%;
            padding: 8px;
            margin-bottom: 10px;
            border: 1px solid #ddd;
            border-radius: 4px;
            box-sizing: border-box;
        }
        .toggle-switch {
            position: relative;
            display: inline-block;
            width: 60px;
            height: 34px;
        }
        .toggle-switch input {
            opacity: 0;
            width: 0;
            height: 0;
        }
        .slider {
            position: absolute;
            cursor: pointer;
            top: 0;
            left: 0;
            right: 0;
            bottom: 0;
            background-color: #ccc;
            transition: .4s;
            border-radius: 34px;
        }
        .slider:before {
            position: absolute;
            content: "";
            height: 26px;
            width: 26px;
            left: 4px;
            bottom: 4px;
            background-color: white;
            transition: .4s;
            border-radius: 50%;
        }
        input:checked + .slider {
            background-color: #2196F3;
        }
        input:checked + .slider:before {
            transform: translateX(26px);
        }
        button {
            background: #2196F3;
            color: white;
            border: none;
            padding: 10px 20px;
            border-radius: 5px;
            cursor: pointer;
            font-size: 16px;
            margin: 5px;
        }
        button:hover {
            background: #0b7dda;
        }
        .status {
            padding: 10px;
            margin: 10px 0;
            border-radius: 5px;
            text-align: center;
            font-weight: bold;
        }
        .status.enabled {
            background: #4CAF50;
            color: white;
        }
        .status.disabled {
            background: #f44336;
            color: white;
        }
        .info {
            background: #e3f2fd;
            padding: 10px;
            border-left: 4px solid #2196F3;
            margin: 10px 0;
        }
    </style>
</head>
<body>
    <div class="container">
        <h1>🔇 Active Noise Cancellation</h1>

        <div id="status" class="status disabled">ANC ВЫКЛЮЧЕН</div>

        <div class="control-group">
            <label>ANC Включен/Выключен</label>
            <label class="toggle-switch">
                <input type="checkbox" id="enabled">
                <span class="slider"></span>
            </label>
        </div>

        <div class="control-group">
            <label>Задержка по расстоянию (метры): <span id="distanceValue">0</span> м</label>
            <input type="range" id="distance" min="0" max="10" step="0.001" value="0.343">
            <small>Расстояние до источника шума</small>
        </div>

        <div class="control-group">
            <label>Задержка (микросекунды): <span id="delayValue">0</span> мкс</label>
            <input type="number" id="delayUs" min="0" max="100000" step="1" value="1000">
            <small>Прямое управление задержкой</small>
        </div>

        <div class="control-group">
            <label>Скорость звука (м/с): <span id="speedValue">343</span> м/с</label>
            <input type="number" id="speedOfSound" min="300" max="400" step="0.1" value="343">
            <small>Зависит от температуры (~343 м/с при 20°C)</small>
        </div>

        <div class="control-group">
            <label>Коэффициент инверсии: <span id="gainValue">1.0</span></label>
            <input type="range" id="inversionGain" min="0" max="2" step="0.01" value="1.0">
            <small>0.0 - нет подавления, 1.0 - полная инверсия, 2.0 - усиленная</small>
        </div>

        <div class="info">
            <strong>ℹ️ Информация:</strong><br>
            Расчетная задержка в сэмплах: <span id="delaySamples">0</span><br>
            Частота дискретизации: <span id="sampleRate">44100</span> Гц<br>
            Размер буфера задержки: 8192 сэмплов
        </div>

        <div style="text-align: center;">
            <button onclick="saveSettings()">💾 Сохранить настройки</button>
            <button onclick="loadSettings()">🔄 Обновить</button>
        </div>
    </div>

    <script>
        let isUpdating = false;

        function updateStatus() {
            const enabled = document.getElementById('enabled').checked;
            const status = document.getElementById('status');
            if (enabled) {
                status.className = 'status enabled';
                status.textContent = 'ANC ВКЛЮЧЕН ✓';
            } else {
                status.className = 'status disabled';
                status.textContent = 'ANC ВЫКЛЮЧЕН';
            }
        }

        function updateDisplayValues() {
            document.getElementById('distanceValue').textContent =
                parseFloat(document.getElementById('distance').value).toFixed(3);
            document.getElementById('delayValue').textContent =
                parseFloat(document.getElementById('delayUs').value).toFixed(0);
            document.getElementById('speedValue').textContent =
                parseFloat(document.getElementById('speedOfSound').value).toFixed(1);
            document.getElementById('gainValue').textContent =
                parseFloat(document.getElementById('inversionGain').value).toFixed(2);
        }

        async function loadSettings() {
            try {
                const response = await fetch('/api/config');
                const config = await response.json();

                isUpdating = true;
                document.getElementById('enabled').checked = config.enabled;
                document.getElementById('distance').value = config.distance;
                document.getElementById('delayUs').value = config.delayUs;
                document.getElementById('speedOfSound').value = config.speedOfSound;
                document.getElementById('inversionGain').value = config.inversionGain;
                document.getElementById('sampleRate').textContent = config.sampleRate;
                document.getElementById('delaySamples').textContent = config.delaySamples;
                isUpdating = false;

                updateStatus();
                updateDisplayValues();
            } catch (error) {
                console.error('Ошибка загрузки настроек:', error);
                alert('Ошибка загрузки настроек');
            }
        }

        async function saveSettings() {
            const config = {
                enabled: document.getElementById('enabled').checked,
                distance: parseFloat(document.getElementById('distance').value),
                delayUs: parseFloat(document.getElementById('delayUs').value),
                speedOfSound: parseFloat(document.getElementById('speedOfSound').value),
                inversionGain: parseFloat(document.getElementById('inversionGain').value)
            };

            try {
                const response = await fetch('/api/config', {
                    method: 'POST',
                    headers: {
                        'Content-Type': 'application/json',
                    },
                    body: JSON.stringify(config)
                });

                if (response.ok) {
                    alert('Настройки сохранены!');
                    loadSettings();
                } else {
                    alert('Ошибка сохранения настроек');
                }
            } catch (error) {
                console.error('Ошибка сохранения:', error);
                alert('Ошибка сохранения настроек');
            }
        }

        // Обновление задержки при изменении расстояния
        document.getElementById('distance').addEventListener('input', function() {
            if (isUpdating) return;
            const distance = parseFloat(this.value);
            const speed = parseFloat(document.getElementById('speedOfSound').value);
            const delayUs = (distance / speed) * 1000000;
            isUpdating = true;
            document.getElementById('delayUs').value = Math.round(delayUs);
            isUpdating = false;
            updateDisplayValues();
        });

        // Обновление расстояния при изменении задержки
        document.getElementById('delayUs').addEventListener('input', function() {
            if (isUpdating) return;
            const delayUs = parseFloat(this.value);
            const speed = parseFloat(document.getElementById('speedOfSound').value);
            const distance = (delayUs / 1000000) * speed;
            isUpdating = true;
            document.getElementById('distance').value = distance.toFixed(3);
            isUpdating = false;
            updateDisplayValues();
        });

        // Пересчет при изменении скорости звука
        document.getElementById('speedOfSound').addEventListener('input', function() {
            const distance = parseFloat(document.getElementById('distance').value);
            const speed = parseFloat(this.value);
            const delayUs = (distance / speed) * 1000000;
            isUpdating = true;
            document.getElementById('delayUs').value = Math.round(delayUs);
            isUpdating = false;
            updateDisplayValues();
        });

        document.getElementById('enabled').addEventListener('change', updateStatus);
        document.getElementById('inversionGain').addEventListener('input', updateDisplayValues);

        // Загрузка настроек при загрузке страницы
        loadSettings();

        // Автообновление каждые 2 секунды
        setInterval(loadSettings, 2000);
    </script>
</body>
</html>
)rawliteral";

  server.send(200, "text/html", html);
}

void handleGetConfig() {
  StaticJsonDocument<512> doc;

  doc["enabled"] = ancConfig.enabled;
  doc["distance"] = ancConfig.distance;
  doc["delayUs"] = ancConfig.delayUs;
  doc["speedOfSound"] = ancConfig.speedOfSound;
  doc["inversionGain"] = ancConfig.inversionGain;
  doc["sampleRate"] = ancConfig.sampleRate;
  doc["delaySamples"] = delaySamples;

  String json;
  serializeJson(doc, json);
  server.send(200, "application/json", json);
}

void handleSetConfig() {
  if (server.hasArg("plain")) {
    StaticJsonDocument<512> doc;
    DeserializationError error = deserializeJson(doc, server.arg("plain"));

    if (!error) {
      ancConfig.enabled = doc["enabled"] | ancConfig.enabled;
      ancConfig.distance = doc["distance"] | ancConfig.distance;
      ancConfig.delayUs = doc["delayUs"] | ancConfig.delayUs;
      ancConfig.speedOfSound = doc["speedOfSound"] | ancConfig.speedOfSound;
      ancConfig.inversionGain = doc["inversionGain"] | ancConfig.inversionGain;

      updateDelayFromMicroseconds();
      saveConfig();

      server.send(200, "application/json", "{\"status\":\"ok\"}");
      return;
    }
  }

  server.send(400, "application/json", "{\"status\":\"error\"}");
}

void setup() {
  Serial.begin(115200);
  Serial.println("\nESP8266 Active Noise Cancellation");

  // Инициализация файловой системы
  if (!LittleFS.begin()) {
    Serial.println("Ошибка монтирования LittleFS");
    LittleFS.format();
    LittleFS.begin();
  }

  // Загрузка конфигурации
  loadConfig();
  updateDelayFromMicroseconds();

  // Очистка буферов
  memset(inputBuffer, 0, sizeof(inputBuffer));
  memset(outputBuffer, 0, sizeof(outputBuffer));
  memset(delayBuffer, 0, sizeof(delayBuffer));

  // Настройка I2S
  setupI2S();

  // Настройка WiFi в режиме точки доступа
  WiFi.mode(WIFI_AP);
  WiFi.softAP(ssid, password);

  IPAddress IP = WiFi.softAPIP();
  Serial.print("AP IP адрес: ");
  Serial.println(IP);

  // Настройка веб-сервера
  server.on("/", handleRoot);
  server.on("/api/config", HTTP_GET, handleGetConfig);
  server.on("/api/config", HTTP_POST, handleSetConfig);

  server.begin();
  Serial.println("HTTP сервер запущен");
  Serial.println("Подключитесь к WiFi: " + String(ssid));
  Serial.println("Откройте браузер: http://" + IP.toString());
}

void loop() {
  server.handleClient();

  // Проверка доступности данных I2S
  if (i2s_rx_available() >= BUFFER_SIZE * 2) {
    // Чтение данных с PCM1808
    size_t bytesRead = 0;
    i2s_read((char*)inputBuffer, BUFFER_SIZE * sizeof(int16_t), &bytesRead);

    // Обработка ANC
    processANC(inputBuffer, outputBuffer, BUFFER_SIZE / 2); // Стерео = 2 канала

    // Примечание: ESP8266 имеет ограничения на одновременную работу I2S RX и TX
    // Для полноценной работы может потребоваться использование внешнего микроконтроллера
    // или переключение между режимами

    // Вывод на PCM5102A (если возможно)
    // i2s_write((char*)outputBuffer, BUFFER_SIZE * sizeof(int16_t));
  }

  yield(); // Даем возможность WiFi обработать события
}
