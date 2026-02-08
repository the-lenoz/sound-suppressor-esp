/*
 * ESP32 Active Noise Cancellation (УЛУЧШЕННАЯ ВЕРСИЯ)
 * PCM1808 (ADC) -> ESP32 -> PCM5102A (DAC)
 *
 * ESP32 имеет ДВА независимых I2S интерфейса, что позволяет
 * одновременно читать с PCM1808 и писать в PCM5102A!
 *
 * Подключение:
 * PCM1808 (I2S RX - I2S0):
 *   SCK  -> GPIO26 (I2S0 BCK)
 *   LRCK -> GPIO25 (I2S0 WS)
 *   DATA -> GPIO22 (I2S0 DIN)
 *
 * PCM5102A (I2S TX - I2S1):
 *   BCK  -> GPIO14 (I2S1 BCK)
 *   LRCK -> GPIO27 (I2S1 WS)
 *   DIN  -> GPIO12 (I2S1 DOUT)
 */

#include <WiFi.h>
#include <WebServer.h>
#include <ArduinoJson.h>
#include <SPIFFS.h>
#include <driver/i2s.h>

// Конфигурация WiFi
const char* ssid = "ANC_ESP32";
const char* password = "12345678";

// Web сервер
WebServer server(80);

// I2S порты
#define I2S_PORT_RX I2S_NUM_0  // Для PCM1808 (прием)
#define I2S_PORT_TX I2S_NUM_1  // Для PCM5102A (передача)

// Частота дискретизации
#define SAMPLE_RATE 44100

// Размер буфера
#define BUFFER_SIZE 512
#define MAX_DELAY_SAMPLES 16384

// Параметры активного шумоподавления
struct ANCConfig {
  float delayUs;
  float distance;
  float speedOfSound;
  bool enabled;
  float inversionGain;
  uint32_t sampleRate;
} ancConfig;

// Буферы
int16_t inputBuffer[BUFFER_SIZE];
int16_t outputBuffer[BUFFER_SIZE];
int16_t delayBuffer[MAX_DELAY_SAMPLES];
uint32_t delayWritePos = 0;
uint32_t delaySamples = 0;

// Мьютекс для защиты конфигурации
SemaphoreHandle_t configMutex;

// Инициализация I2S RX (для PCM1808)
void setupI2S_RX() {
  i2s_config_t i2s_config_rx = {
    .mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_RX),
    .sample_rate = SAMPLE_RATE,
    .bits_per_sample = I2S_BITS_PER_SAMPLE_16BIT,
    .channel_format = I2S_CHANNEL_FMT_RIGHT_LEFT,
    .communication_format = I2S_COMM_FORMAT_STAND_I2S,
    .intr_alloc_flags = ESP_INTR_FLAG_LEVEL1,
    .dma_buf_count = 8,
    .dma_buf_len = BUFFER_SIZE,
    .use_apll = true,
    .tx_desc_auto_clear = false,
    .fixed_mclk = 0
  };

  i2s_pin_config_t pin_config_rx = {
    .bck_io_num = 26,
    .ws_io_num = 25,
    .data_out_num = I2S_PIN_NO_CHANGE,
    .data_in_num = 22
  };

  i2s_driver_install(I2S_PORT_RX, &i2s_config_rx, 0, NULL);
  i2s_set_pin(I2S_PORT_RX, &pin_config_rx);
  i2s_zero_dma_buffer(I2S_PORT_RX);
}

// Инициализация I2S TX (для PCM5102A)
void setupI2S_TX() {
  i2s_config_t i2s_config_tx = {
    .mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_TX),
    .sample_rate = SAMPLE_RATE,
    .bits_per_sample = I2S_BITS_PER_SAMPLE_16BIT,
    .channel_format = I2S_CHANNEL_FMT_RIGHT_LEFT,
    .communication_format = I2S_COMM_FORMAT_STAND_I2S,
    .intr_alloc_flags = ESP_INTR_FLAG_LEVEL1,
    .dma_buf_count = 8,
    .dma_buf_len = BUFFER_SIZE,
    .use_apll = true,
    .tx_desc_auto_clear = true,
    .fixed_mclk = 0
  };

  i2s_pin_config_t pin_config_tx = {
    .bck_io_num = 14,
    .ws_io_num = 27,
    .data_out_num = 12,
    .data_in_num = I2S_PIN_NO_CHANGE
  };

  i2s_driver_install(I2S_PORT_TX, &i2s_config_tx, 0, NULL);
  i2s_set_pin(I2S_PORT_TX, &pin_config_tx);
  i2s_zero_dma_buffer(I2S_PORT_TX);
}

// Обработка активного шумоподавления
void processANC(int16_t* input, int16_t* output, uint32_t samples) {
  xSemaphoreTake(configMutex, portMAX_DELAY);
  bool enabled = ancConfig.enabled;
  float gain = ancConfig.inversionGain;
  uint32_t delay = delaySamples;
  xSemaphoreGive(configMutex);

  if (!enabled) {
    // Если ANC выключен, выводим тишину
    memset(output, 0, samples * sizeof(int16_t));
    return;
  }

  for (uint32_t i = 0; i < samples; i++) {
    // Записываем входной сигнал в буфер задержки
    delayBuffer[delayWritePos] = input[i];

    // Читаем сигнал с задержкой
    uint32_t readPos = (delayWritePos + MAX_DELAY_SAMPLES - delay) % MAX_DELAY_SAMPLES;
    int16_t delayedSample = delayBuffer[readPos];

    // Инвертируем фазу и применяем коэффициент усиления
    int32_t inverted = -(int32_t)(delayedSample * gain);

    // Ограничиваем значение
    if (inverted > 32767) inverted = 32767;
    if (inverted < -32768) inverted = -32768;

    output[i] = (int16_t)inverted;

    // Обновляем позицию записи
    delayWritePos = (delayWritePos + 1) % MAX_DELAY_SAMPLES;
  }
}

// Задача обработки аудио (на отдельном ядре)
void audioTask(void* parameter) {
  Serial.println("Аудио задача запущена на ядре: " + String(xPortGetCoreID()));

  size_t bytesRead = 0;
  size_t bytesWritten = 0;

  while (true) {
    // Чтение с PCM1808
    i2s_read(I2S_PORT_RX, inputBuffer, BUFFER_SIZE * sizeof(int16_t), &bytesRead, portMAX_DELAY);

    if (bytesRead > 0) {
      uint32_t samplesRead = bytesRead / sizeof(int16_t);

      // Обработка ANC
      processANC(inputBuffer, outputBuffer, samplesRead);

      // Вывод на PCM5102A
      i2s_write(I2S_PORT_TX, outputBuffer, samplesRead * sizeof(int16_t), &bytesWritten, portMAX_DELAY);
    }

    // Даем возможность другим задачам выполняться
    taskYIELD();
  }
}

// Обновление задержки
void updateDelay() {
  xSemaphoreTake(configMutex, portMAX_DELAY);
  delaySamples = (uint32_t)((ancConfig.delayUs / 1000000.0) * ancConfig.sampleRate);
  if (delaySamples >= MAX_DELAY_SAMPLES) {
    delaySamples = MAX_DELAY_SAMPLES - 1;
  }
  xSemaphoreGive(configMutex);
}

// Загрузка/сохранение конфигурации
void loadConfig() {
  if (SPIFFS.exists("/config.json")) {
    File file = SPIFFS.open("/config.json", "r");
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
        ancConfig.sampleRate = doc["sampleRate"] | SAMPLE_RATE;
        updateDelay();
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
  ancConfig.sampleRate = SAMPLE_RATE;
  updateDelay();
}

void saveConfig() {
  StaticJsonDocument<512> doc;
  xSemaphoreTake(configMutex, portMAX_DELAY);
  doc["delayUs"] = ancConfig.delayUs;
  doc["distance"] = ancConfig.distance;
  doc["speedOfSound"] = ancConfig.speedOfSound;
  doc["enabled"] = ancConfig.enabled;
  doc["inversionGain"] = ancConfig.inversionGain;
  doc["sampleRate"] = ancConfig.sampleRate;
  xSemaphoreGive(configMutex);

  File file = SPIFFS.open("/config.json", "w");
  if (file) {
    serializeJson(doc, file);
    file.close();
  }
}

// Обработчики HTTP
void handleRoot() {
  // Используем тот же HTML из esp8266_anc.ino
  String html = R"rawliteral(
<!DOCTYPE html>
<html>
<head>
    <meta charset="UTF-8">
    <meta name="viewport" content="width=device-width, initial-scale=1.0">
    <title>ESP32 Active Noise Cancellation</title>
    <style>
        body { font-family: Arial, sans-serif; max-width: 800px; margin: 0 auto; padding: 20px; background: #f0f0f0; }
        .container { background: white; border-radius: 10px; padding: 20px; box-shadow: 0 2px 10px rgba(0,0,0,0.1); }
        h1 { color: #333; text-align: center; }
        .control-group { margin: 20px 0; padding: 15px; background: #f9f9f9; border-radius: 5px; }
        label { display: block; margin-bottom: 5px; font-weight: bold; color: #555; }
        input[type="number"], input[type="range"] { width: 100%; padding: 8px; margin-bottom: 10px; border: 1px solid #ddd; border-radius: 4px; box-sizing: border-box; }
        .toggle-switch { position: relative; display: inline-block; width: 60px; height: 34px; }
        .toggle-switch input { opacity: 0; width: 0; height: 0; }
        .slider { position: absolute; cursor: pointer; top: 0; left: 0; right: 0; bottom: 0; background-color: #ccc; transition: .4s; border-radius: 34px; }
        .slider:before { position: absolute; content: ""; height: 26px; width: 26px; left: 4px; bottom: 4px; background-color: white; transition: .4s; border-radius: 50%; }
        input:checked + .slider { background-color: #2196F3; }
        input:checked + .slider:before { transform: translateX(26px); }
        button { background: #2196F3; color: white; border: none; padding: 10px 20px; border-radius: 5px; cursor: pointer; font-size: 16px; margin: 5px; }
        button:hover { background: #0b7dda; }
        .status { padding: 10px; margin: 10px 0; border-radius: 5px; text-align: center; font-weight: bold; }
        .status.enabled { background: #4CAF50; color: white; }
        .status.disabled { background: #f44336; color: white; }
        .info { background: #e3f2fd; padding: 10px; border-left: 4px solid #2196F3; margin: 10px 0; }
    </style>
</head>
<body>
    <div class="container">
        <h1>🔇 Active Noise Cancellation (ESP32)</h1>
        <div id="status" class="status disabled">ANC ВЫКЛЮЧЕН</div>
        <div class="control-group">
            <label>ANC Включен/Выключен</label>
            <label class="toggle-switch"><input type="checkbox" id="enabled"><span class="slider"></span></label>
        </div>
        <div class="control-group">
            <label>Задержка по расстоянию (метры): <span id="distanceValue">0</span> м</label>
            <input type="range" id="distance" min="0" max="10" step="0.001" value="0.343">
        </div>
        <div class="control-group">
            <label>Задержка (микросекунды): <span id="delayValue">0</span> мкс</label>
            <input type="number" id="delayUs" min="0" max="370000" step="1" value="1000">
        </div>
        <div class="control-group">
            <label>Скорость звука (м/с): <span id="speedValue">343</span> м/с</label>
            <input type="number" id="speedOfSound" min="300" max="400" step="0.1" value="343">
        </div>
        <div class="control-group">
            <label>Коэффициент инверсии: <span id="gainValue">1.0</span></label>
            <input type="range" id="inversionGain" min="0" max="2" step="0.01" value="1.0">
        </div>
        <div class="info">
            <strong>ℹ️ Информация:</strong><br>
            Задержка в сэмплах: <span id="delaySamples">0</span><br>
            Частота: <span id="sampleRate">44100</span> Гц<br>
            Макс. задержка: 16384 сэмпла (~370 мс)
        </div>
        <div style="text-align: center;">
            <button onclick="saveSettings()">💾 Сохранить</button>
            <button onclick="loadSettings()">🔄 Обновить</button>
        </div>
    </div>
    <script>
        let isUpdating = false;
        function updateStatus() {
            const enabled = document.getElementById('enabled').checked;
            const status = document.getElementById('status');
            status.className = enabled ? 'status enabled' : 'status disabled';
            status.textContent = enabled ? 'ANC ВКЛЮЧЕН ✓' : 'ANC ВЫКЛЮЧЕН';
        }
        function updateDisplayValues() {
            document.getElementById('distanceValue').textContent = parseFloat(document.getElementById('distance').value).toFixed(3);
            document.getElementById('delayValue').textContent = parseFloat(document.getElementById('delayUs').value).toFixed(0);
            document.getElementById('speedValue').textContent = parseFloat(document.getElementById('speedOfSound').value).toFixed(1);
            document.getElementById('gainValue').textContent = parseFloat(document.getElementById('inversionGain').value).toFixed(2);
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
                console.error('Ошибка:', error);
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
                    headers: { 'Content-Type': 'application/json' },
                    body: JSON.stringify(config)
                });
                if (response.ok) { alert('Сохранено!'); loadSettings(); }
            } catch (error) {
                console.error('Ошибка:', error);
            }
        }
        document.getElementById('distance').addEventListener('input', function() {
            if (isUpdating) return;
            const distance = parseFloat(this.value);
            const speed = parseFloat(document.getElementById('speedOfSound').value);
            isUpdating = true;
            document.getElementById('delayUs').value = Math.round((distance / speed) * 1000000);
            isUpdating = false;
            updateDisplayValues();
        });
        document.getElementById('delayUs').addEventListener('input', function() {
            if (isUpdating) return;
            const delayUs = parseFloat(this.value);
            const speed = parseFloat(document.getElementById('speedOfSound').value);
            isUpdating = true;
            document.getElementById('distance').value = ((delayUs / 1000000) * speed).toFixed(3);
            isUpdating = false;
            updateDisplayValues();
        });
        document.getElementById('speedOfSound').addEventListener('input', function() {
            const distance = parseFloat(document.getElementById('distance').value);
            isUpdating = true;
            document.getElementById('delayUs').value = Math.round((distance / parseFloat(this.value)) * 1000000);
            isUpdating = false;
            updateDisplayValues();
        });
        document.getElementById('enabled').addEventListener('change', updateStatus);
        document.getElementById('inversionGain').addEventListener('input', updateDisplayValues);
        loadSettings();
        setInterval(loadSettings, 2000);
    </script>
</body>
</html>
)rawliteral";
  server.send(200, "text/html", html);
}

void handleGetConfig() {
  StaticJsonDocument<512> doc;
  xSemaphoreTake(configMutex, portMAX_DELAY);
  doc["enabled"] = ancConfig.enabled;
  doc["distance"] = ancConfig.distance;
  doc["delayUs"] = ancConfig.delayUs;
  doc["speedOfSound"] = ancConfig.speedOfSound;
  doc["inversionGain"] = ancConfig.inversionGain;
  doc["sampleRate"] = ancConfig.sampleRate;
  doc["delaySamples"] = delaySamples;
  xSemaphoreGive(configMutex);
  String json;
  serializeJson(doc, json);
  server.send(200, "application/json", json);
}

void handleSetConfig() {
  if (server.hasArg("plain")) {
    StaticJsonDocument<512> doc;
    DeserializationError error = deserializeJson(doc, server.arg("plain"));
    if (!error) {
      xSemaphoreTake(configMutex, portMAX_DELAY);
      ancConfig.enabled = doc["enabled"] | ancConfig.enabled;
      ancConfig.distance = doc["distance"] | ancConfig.distance;
      ancConfig.delayUs = doc["delayUs"] | ancConfig.delayUs;
      ancConfig.speedOfSound = doc["speedOfSound"] | ancConfig.speedOfSound;
      ancConfig.inversionGain = doc["inversionGain"] | ancConfig.inversionGain;
      xSemaphoreGive(configMutex);
      updateDelay();
      saveConfig();
      server.send(200, "application/json", "{\"status\":\"ok\"}");
      return;
    }
  }
  server.send(400, "application/json", "{\"status\":\"error\"}");
}

void setup() {
  Serial.begin(115200);
  Serial.println("\nESP32 Active Noise Cancellation");

  // Создание мьютекса
  configMutex = xSemaphoreCreateMutex();

  // Инициализация SPIFFS
  if (!SPIFFS.begin(true)) {
    Serial.println("Ошибка SPIFFS");
  }

  // Загрузка конфигурации
  loadConfig();

  // Очистка буферов
  memset(delayBuffer, 0, sizeof(delayBuffer));

  // Настройка I2S
  Serial.println("Настройка I2S RX (PCM1808)...");
  setupI2S_RX();

  Serial.println("Настройка I2S TX (PCM5102A)...");
  setupI2S_TX();

  // Настройка WiFi
  WiFi.mode(WIFI_AP);
  WiFi.softAP(ssid, password);
  Serial.print("AP IP: ");
  Serial.println(WiFi.softAPIP());

  // Веб-сервер
  server.on("/", handleRoot);
  server.on("/api/config", HTTP_GET, handleGetConfig);
  server.on("/api/config", HTTP_POST, handleSetConfig);
  server.begin();
  Serial.println("HTTP сервер запущен");

  // Запуск аудио задачи на ядре 0
  xTaskCreatePinnedToCore(
    audioTask,      // Функция задачи
    "AudioTask",    // Имя
    8192,           // Размер стека
    NULL,           // Параметры
    2,              // Приоритет
    NULL,           // Хэндл
    0               // Ядро 0
  );

  Serial.println("Система готова!");
}

void loop() {
  server.handleClient();
  delay(1);
}
