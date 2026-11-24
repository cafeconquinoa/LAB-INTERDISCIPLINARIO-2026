/*
  PROYECTO: CORTAFUEGO LA REINA

  Placa: ESP32 Dev Module
  Monitor Serie: 115200 baudios

  SENSORES:
  DHT22   -> GPIO 18
  DS18B20 -> GPIO 4
  DSM501A -> GPIO 32 y 33

  COMUNICACION:
  WiFi + MQTT + Dashboard web

  Prototipo experimental de monitoreo ambiental.
*/

#include <WiFi.h>
#include <PubSubClient.h>
#include <DHT.h>
#include <OneWire.h>
#include <DallasTemperature.h>
#include "secrets.h"

// =====================================================
// PINES DEL PROTOTIPO
// =====================================================

// DHT22
#define PIN_DHT 18
#define DHTTYPE DHT22

// DS18B20
#define PIN_DS18B20 4

// DSM501A
// Pin 1 -> Sin conectar
// Pin 2 -> GPIO 32 con divisor de voltaje
// Pin 3 -> VIN 5V
// Pin 4 -> GPIO 33 con divisor de voltaje
// Pin 5 -> GND

#define VOUT2 32
#define VOUT1 33

// Buzzer activo
#define PIN_BUZZER 27

// =====================================================
// CONFIGURACION WIFI
// =====================================================

const char* ssid = WIFI_SSID;
const char* password = WIFI_PASSWORD;

// =====================================================
// CONFIGURACION MQTT
// =====================================================

const char* mqtt_server = "broker.hivemq.com";
const int mqtt_port = 1883;

const char* mqtt_topic =
  "cortafuego/grupo1/nodo1/estado";

WiFiClient espClient;
PubSubClient client(espClient);

// =====================================================
// INTERVALOS DE TIEMPO
// =====================================================

const unsigned long INTERVALO_TEMP = 2000UL;
const unsigned long INTERVALO_MQTT = 2000UL;
const unsigned long INTERVALO_POLVO = 30000000UL;
const unsigned long CALENTAMIENTO = 60000UL;

// Temperatura y humedad: 2 segundos
// Publicacion MQTT: 2 segundos
// Medicion DSM501A: 30 segundos
// Calentamiento DSM501A: 60 segundos

unsigned long ultimaPublicacion = 0;
unsigned long ultimaMedicion = 0;
unsigned long ultimaLecturaOK = 0;

unsigned long ultimoIntentoWiFi = 0;
unsigned long ultimoIntentoMQTT = 0;

unsigned long inicioCalentamiento = 0;
unsigned long inicioPolvo = 0;

// =====================================================
// UMBRALES DE ALERTA EXPERIMENTALES
// =====================================================

const float UMBRAL_ALERTA = 25.0;
const float UMBRAL_CRITICO = 30.0;

const float UMBRAL_HUM_ADV = 30.0;
const float UMBRAL_HUM_CRITICO = 20.0;

// =====================================================
// OBJETOS DE LOS SENSORES
// =====================================================

DHT dht(PIN_DHT, DHTTYPE);

OneWire oneWire(PIN_DS18B20);
DallasTemperature ds18b20(&oneWire);

// =====================================================
// DATOS ACTUALES
// =====================================================

float temperaturaAire = NAN;
float humedadAire = NAN;
float temperaturaSuelo = DEVICE_DISCONNECTED_C;

// Porcentaje de ocupacion LOW del DSM501A
float dsmVout2Pct = NAN;
float dsmVout1Pct = NAN;

bool dsmValido = false;
bool sensorPolvoListo = false;

// =====================================================
// VARIABLES DSM501A
// =====================================================

volatile unsigned long tiempoLOW2 = 0;
volatile unsigned long tiempoLOW1 = 0;

volatile unsigned long inicioLOW2 = 0;
volatile unsigned long inicioLOW1 = 0;

volatile bool estadoLOW2 = false;
volatile bool estadoLOW1 = false;

portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;

// =====================================================
// HISTORIAL
// =====================================================

const int MAX_HIST = 30;

float historialTemp[MAX_HIST];
float historialHum[MAX_HIST];

int historialCount = 0;

void guardarHistorial(float t, float h) {

  if (historialCount < MAX_HIST) {

    historialTemp[historialCount] = t;
    historialHum[historialCount] = h;

    historialCount++;

  } else {

    for (int i = 0; i < MAX_HIST - 1; i++) {

      historialTemp[i] = historialTemp[i + 1];
      historialHum[i] = historialHum[i + 1];
    }

    historialTemp[MAX_HIST - 1] = t;
    historialHum[MAX_HIST - 1] = h;
  }
}

// =====================================================
// INTERRUPCION DSM501A - VOUT2
// =====================================================

void IRAM_ATTR detectarPulso2() {

  portENTER_CRITICAL_ISR(&mux);

  unsigned long ahora = micros();

  bool bajo = digitalRead(VOUT2) == LOW;

  if (bajo && !estadoLOW2) {

    inicioLOW2 = ahora;
    estadoLOW2 = true;

  } else if (!bajo && estadoLOW2) {

    tiempoLOW2 += ahora - inicioLOW2;
    estadoLOW2 = false;
  }

  portEXIT_CRITICAL_ISR(&mux);
}

// =====================================================
// INTERRUPCION DSM501A - VOUT1
// =====================================================

void IRAM_ATTR detectarPulso1() {

  portENTER_CRITICAL_ISR(&mux);

  unsigned long ahora = micros();

  bool bajo = digitalRead(VOUT1) == LOW;

  if (bajo && !estadoLOW1) {

    inicioLOW1 = ahora;
    estadoLOW1 = true;

  } else if (!bajo && estadoLOW1) {

    tiempoLOW1 += ahora - inicioLOW1;
    estadoLOW1 = false;
  }

  portEXIT_CRITICAL_ISR(&mux);
}

// =====================================================
// ESTADO GENERAL
// =====================================================

String estadoActual() {

  if (isnan(temperaturaAire) || isnan(humedadAire)) {

    return "SIN_DATOS";
  }

  if (temperaturaAire >= UMBRAL_CRITICO ||
      humedadAire < UMBRAL_HUM_CRITICO) {

    return "CRITICO";
  }

  if (temperaturaAire >= UMBRAL_ALERTA ||
      humedadAire < UMBRAL_HUM_ADV) {

    return "ADVERTENCIA";
  }

  return "NORMAL";
}

// =====================================================
// BUZZER
// =====================================================

void actualizarBuzzer() {

  String estado = estadoActual();

  if (estado == "NORMAL" ||
      estado == "SIN_DATOS") {

    digitalWrite(PIN_BUZZER, LOW);

    return;
  }

  // Sonido intermitente

  bool encendido = ((millis() / 300) % 2) == 0;

  digitalWrite(
    PIN_BUZZER,
    encendido ? HIGH : LOW
  );
}

// =====================================================
// LEER DHT22 Y DS18B20
// =====================================================

void leerSensores() {

  // DHT22

  float h = dht.readHumidity();
  float t = dht.readTemperature();

  if (!isnan(h) && !isnan(t)) {

    humedadAire = h;
    temperaturaAire = t;

    ultimaLecturaOK = millis();

    guardarHistorial(temperaturaAire, humedadAire);

  } else {

    temperaturaAire = NAN;
    humedadAire = NAN;
  }

  // DS18B20

  ds18b20.requestTemperatures();

  temperaturaSuelo = ds18b20.getTempCByIndex(0);

  // Mostrar resultados

  Serial.println("============================");
  Serial.println("RESUMEN DE SENSORES");

  if (!isnan(temperaturaAire) &&
      !isnan(humedadAire)) {

    Serial.print("Temperatura aire: ");
    Serial.print(temperaturaAire, 1);
    Serial.println(" C");

    Serial.print("Humedad ambiente: ");
    Serial.print(humedadAire, 1);
    Serial.println(" %");

  } else {

    Serial.println("ERROR: DHT22 no responde");
  }

  if (temperaturaSuelo != DEVICE_DISCONNECTED_C) {

    Serial.print("Temperatura suelo: ");
    Serial.print(temperaturaSuelo, 2);
    Serial.println(" C");

  } else {

    Serial.println("ERROR: DS18B20 no responde");
  }

  // Ultima lectura del DSM501A

  if (dsmValido) {

    Serial.print("DSM501A VOUT2: ");
    Serial.print(dsmVout2Pct, 3);
    Serial.println(" %");

    Serial.print("DSM501A VOUT1: ");
    Serial.print(dsmVout1Pct, 3);
    Serial.println(" %");

  } else if (!sensorPolvoListo) {

    Serial.println("DSM501A: Calentando...");

  } else {

    Serial.println("DSM501A: Esperando medicion");
  }

  Serial.print("Estado: ");
  Serial.println(estadoActual());

  Serial.println("============================");
}

// =====================================================
// LEER DSM501A
// =====================================================

void leerPolvo() {

  // Calentamiento sin detener los otros sensores

  if (!sensorPolvoListo) {

    if (millis() - inicioCalentamiento
        >= CALENTAMIENTO) {

      portENTER_CRITICAL(&mux);

      unsigned long ahora = micros();

      tiempoLOW2 = 0;
      tiempoLOW1 = 0;

      estadoLOW2 = digitalRead(VOUT2) == LOW;
      estadoLOW1 = digitalRead(VOUT1) == LOW;

      inicioLOW2 = ahora;
      inicioLOW1 = ahora;
      inicioPolvo = ahora;

      portEXIT_CRITICAL(&mux);

      sensorPolvoListo = true;

      Serial.println("DSM501A listo para medir.");
    }

    return;
  }

  // Medicion cada 30 segundos

  if (micros() - inicioPolvo >= INTERVALO_POLVO) {

    portENTER_CRITICAL(&mux);

    unsigned long ahora = micros();

    unsigned long duracion = ahora - inicioPolvo;

    unsigned long acumulado2 = tiempoLOW2;
    unsigned long acumulado1 = tiempoLOW1;

    // Incluir pulsos que aun no terminan

    if (estadoLOW2) {

      acumulado2 += ahora - inicioLOW2;
    }

    if (estadoLOW1) {

      acumulado1 += ahora - inicioLOW1;
    }

    // Reiniciar ventana de medicion

    tiempoLOW2 = 0;
    tiempoLOW1 = 0;

    inicioLOW2 = ahora;
    inicioLOW1 = ahora;
    inicioPolvo = ahora;

    portEXIT_CRITICAL(&mux);

    // Calcular porcentaje de ocupacion LOW

    dsmVout2Pct = acumulado2 * 100.0 / duracion;
    dsmVout1Pct = acumulado1 * 100.0 / duracion;

    // Comprobar rango numerico de la medicion
    // El 0 % tambien es una lectura valida

    dsmValido =
      dsmVout2Pct >= 0 && dsmVout2Pct <= 100 &&
      dsmVout1Pct >= 0 && dsmVout1Pct <= 100;

    Serial.println("============================");
    Serial.println("NUEVA MEDICION DSM501A");

    Serial.print("VOUT2 - GPIO 32: ");
    Serial.print(dsmVout2Pct, 3);
    Serial.println(" %");

    Serial.print("VOUT1 - GPIO 33: ");
    Serial.print(dsmVout1Pct, 3);
    Serial.println(" %");

    Serial.println("============================");
  }
}

// =====================================================
// CREAR JSON PARA EL DASHBOARD
// =====================================================

String crearJSON() {

  String json;

  json.reserve(1900);

  json += "{";

  json += "\"lecturas\":";
  json += isnan(temperaturaAire)
    ? "0" : String(historialCount);

  json += ",\"edadMs\":";
  json += ultimaLecturaOK == 0
    ? "999999" : String(millis() - ultimaLecturaOK);

  // Temperatura del aire

  json += ",\"temperatura\":";
  json += isnan(temperaturaAire)
    ? "null" : String(temperaturaAire, 1);

  // Humedad ambiental

  json += ",\"humedad\":";
  json += isnan(humedadAire)
    ? "null" : String(humedadAire, 1);

  // Temperatura del suelo

  json += ",\"temperaturaSuelo\":";
  json += temperaturaSuelo == DEVICE_DISCONNECTED_C
    ? "null" : String(temperaturaSuelo, 2);

  // DSM501A - ambas salidas

  json += ",\"dsmVout2Pct\":";
  json += dsmValido
    ? String(dsmVout2Pct, 3) : "null";

  json += ",\"dsmVout1Pct\":";
  json += dsmValido
    ? String(dsmVout1Pct, 3) : "null";

  json += ",\"dsmValido\":";
  json += dsmValido ? "true" : "false";

  json += ",\"dsmCalentando\":";
  json += sensorPolvoListo ? "false" : "true";

  // Estado general

  json += ",\"estado\":\"";
  json += estadoActual();
  json += "\"";

  // Umbrales

  json += ",\"umbralAlerta\":";
  json += String(UMBRAL_ALERTA, 1);

  json += ",\"umbralCritico\":";
  json += String(UMBRAL_CRITICO, 1);

  json += ",\"umbralHumAdv\":";
  json += String(UMBRAL_HUM_ADV, 1);

  json += ",\"umbralHumCrit\":";
  json += String(UMBRAL_HUM_CRITICO, 1);

  // Historial de temperatura

  json += ",\"historialTemp\":[";

  for (int i = 0; i < historialCount; i++) {

    if (i > 0) json += ",";

    json += String(historialTemp[i], 1);
  }

  json += "]";

  // Historial de humedad

  json += ",\"historialHum\":[";

  for (int i = 0; i < historialCount; i++) {

    if (i > 0) json += ",";

    json += String(historialHum[i], 1);
  }

  json += "]";

  json += "}";

  return json;
}

// =====================================================
// MANTENER CONEXION WIFI Y MQTT
// =====================================================

void mantenerConexion() {

  unsigned long ahora = millis();

  // Reconectar WiFi

  if (WiFi.status() != WL_CONNECTED) {

    if (ahora - ultimoIntentoWiFi >= 10000UL) {

      ultimoIntentoWiFi = ahora;

      Serial.println("Reconectando WiFi...");

      WiFi.reconnect();
    }

    return;
  }

  // Reconectar MQTT

  if (!client.connected()) {

    if (ahora - ultimoIntentoMQTT >= 5000UL) {

      ultimoIntentoMQTT = ahora;

      String id = "Cortafuego-";

      id += String(
        (uint32_t)ESP.getEfuseMac(), HEX
      );

      Serial.print("Conectando MQTT...");

      if (client.connect(id.c_str())) {

        Serial.println(" conectado");

        Serial.print("IP ESP32: ");
        Serial.println(WiFi.localIP());

        Serial.print("Topic MQTT: ");
        Serial.println(mqtt_topic);

      } else {

        Serial.print("Error MQTT: ");
        Serial.println(client.state());
      }
    }

    return;
  }

  client.loop();
}

// =====================================================
// CONFIGURACION INICIAL
// =====================================================

void setup() {

  Serial.begin(115200);

  // Inicializar sensores

  dht.begin();
  ds18b20.begin();

  // Configurar DSM501A

  pinMode(VOUT2, INPUT);
  pinMode(VOUT1, INPUT);

  estadoLOW2 = digitalRead(VOUT2) == LOW;
  estadoLOW1 = digitalRead(VOUT1) == LOW;

  inicioLOW2 = micros();
  inicioLOW1 = micros();

  attachInterrupt(
    digitalPinToInterrupt(VOUT2),
    detectarPulso2,
    CHANGE
  );

  attachInterrupt(
    digitalPinToInterrupt(VOUT1),
    detectarPulso1,
    CHANGE
  );

  inicioCalentamiento = millis();

  // Configurar buzzer

  pinMode(PIN_BUZZER, OUTPUT);
  digitalWrite(PIN_BUZZER, LOW);

  // Iniciar WiFi

  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);

  WiFi.begin(ssid, password);

  ultimoIntentoWiFi = millis();
  ultimoIntentoMQTT = millis() - 5000UL;

  // Configurar MQTT

  client.setServer(mqtt_server, mqtt_port);
  client.setBufferSize(2048);
  client.setSocketTimeout(2);

  Serial.println("============================");
  Serial.println("CORTAFUEGO LA REINA");
  Serial.println("DHT22: GPIO 18");
  Serial.println("DS18B20: GPIO 4");
  Serial.println("DSM501A: GPIO 32 y 33");
  Serial.println("DSM501A calentando: 60 segundos");
  Serial.println("Conectando WiFi...");
  Serial.println("============================");

  ultimaMedicion = millis();
}

// =====================================================
// PROGRAMA PRINCIPAL
// =====================================================

void loop() {

  // Medicion de particulas

  leerPolvo();

  // Actualizar buzzer

  actualizarBuzzer();

  // Mantener comunicacion

  mantenerConexion();

  // Leer temperatura y humedad cada 2 segundos

  if (millis() - ultimaMedicion >= INTERVALO_TEMP) {

    ultimaMedicion = millis();

    leerSensores();
  }

  // Publicar los datos por MQTT

  if (client.connected() &&
      WiFi.status() == WL_CONNECTED &&
      millis() - ultimaPublicacion >= INTERVALO_MQTT) {

    ultimaPublicacion = millis();

    String mensaje = crearJSON();

    bool enviado = client.publish(
      mqtt_topic,
      mensaje.c_str()
    );

    if (enviado) {

      Serial.println("Datos enviados por MQTT:");
      Serial.println(mensaje);

    } else {

      Serial.println("ERROR al publicar MQTT");
    }
  }

  delay(1);
}