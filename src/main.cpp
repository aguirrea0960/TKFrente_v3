#include <ESP8266React.h>
#ifdef ESP32
#include <Preferences.h>
#include <nvs_flash.h>

#endif
#include <TankMqttSettingsService.h>
#include <TankSettingsService.h>
#include <TankStateService.h>
#include <DiagnosticsService.h>

#if defined(ESP32)
// Caché en RAM de los valores NVS: se cargan una sola vez al arrancar y solo
// se accede a flash/NVS cuando hay un cambio real en el parámetro.
static bool nvCacheLoaded = false;
static bool nvFillingCache = false;
static String nvLastCutCache = "Ninguno";

void initNvCache() {
  if (nvCacheLoaded)
    return;
  Preferences prefs;
  if (prefs.begin("tk_nv", true)) {
    nvFillingCache = prefs.getBool("filling", false);
    nvLastCutCache = prefs.getString("last_cut", "Ninguno");
    prefs.end();
  }
  nvCacheLoaded = true;
}

void setNvFillingFlag(bool active) {
  initNvCache();
  if (nvFillingCache == active) {
    return; // Sin cambios: no tocar NVS/flash
  }
  Preferences prefs;
  if (prefs.begin("tk_nv", false)) {
    prefs.putBool("filling", active);
    prefs.end();
    nvFillingCache = active;
    DiagnosticsService::log("NV: Llenado %s", active ? "ACTIVO" : "INACTIVO");
  }
}

bool getNvFillingFlag() {
  initNvCache();
  return nvFillingCache;
}

uint32_t incrementNvBootCount() {
  uint32_t cnt = 0;
  Preferences prefs;
  if (prefs.begin("tk_nv", false)) {
    cnt = prefs.getUInt("boots", 0) + 1;
    prefs.putUInt("boots", cnt);
    prefs.end();
  }
  return cnt;
}

void setNvLastCutReason(const char *reason) {
  if (!reason)
    return;
  initNvCache();
  if (nvLastCutCache.equals(reason)) {
    return; // Sin cambios: no tocar NVS/flash
  }
  Preferences prefs;
  if (prefs.begin("tk_nv", false)) {
    prefs.putString("last_cut", reason);
    prefs.end();
    nvLastCutCache = reason;
  }
}

String getNvLastCutReason() {
  initNvCache();
  return nvLastCutCache;
}
#else
void initNvCache() {}
void setNvFillingFlag(bool active) {}
bool getNvFillingFlag() { return false; }
uint32_t incrementNvBootCount() { return 0; }
void setNvLastCutReason(const char *reason) {}
String getNvLastCutReason() { return "N/A"; }
#endif

// Cola diferida para escribir motivo de corte en NVS desde loop() (nunca desde
// tareas AsyncTCP/WebSocket/MQTT para evitar stack overflow o panic de NVS):
volatile bool pendingNvCutWrite = false;
char pendingNvCutBuf[48] = {0};

void queueNvLastCutReason(const char *reason) {
  snprintf(pendingNvCutBuf, sizeof(pendingNvCutBuf), "%s",
           reason ? reason : "Desconocido");
  pendingNvCutWrite = true;
}

// SoftwareSerial is only needed on ESP8266
#ifndef ESP32
#include <SoftwareSerial.h>
#endif

#ifdef ESP32
#include <HTTPClient.h>
#include <WiFiClient.h>
#else
#include <ESP8266HTTPClient.h>
#include <WiFiClient.h>
#endif

#undef ARDUHAL_LOG_LEVEL
#define ARDUHAL_LOG_LEVEL (-1)

#define SERIAL_BAUD_RATE 115200
#define SENSOR_BAUD_RATE 9600
#define SENSOR_HLD_VALID_TIME                                                  \
  50 // 5 Segundos en ticks de 100mS para indicar alto nivel validado.

// Estados de procesamiento de medicion de Nivel Ultrasónico:
#define SS_CMD 0   // Enviar comando a sensor.
#define SS_READ 1  // Leer valor de medicion de Distancia.
#define SS_CALC 2  // Calcular Distancia hasta nivel del Agua del Tanque.
#define SS_LEVEL 3 // Calcular el nivel % de altura de agua.
#define SS_REST 4  // Tiempo de descanso...

#define BINARY_DATA 1

#define MAX_BUFFER_SIZE 16 // maximo de bytes en buffer.

AsyncWebServer server(80);

ESP8266React esp8266React(&server);

TankMqttSettingsService tankMqttSettingsService = TankMqttSettingsService(
    &server, esp8266React.getFS(), esp8266React.getSecurityManager());

TankStateService tankStateService =
    TankStateService(&server, esp8266React.getSecurityManager(),
                     esp8266React.getMqttClient(), &tankMqttSettingsService);

TankSettingsService tankSettingsService = TankSettingsService(
    &server, esp8266React.getFS(), esp8266React.getSecurityManager());

DiagnosticsService diagnosticsService(&server);

#if defined(ESP32)
#define sensor Serial1 // Usar puerto de Hardware.
#else
SoftwareSerial sensor(SS_RX, SS_TX);
#endif

/*********************************************************************************************************************************\
 * HC-SR04, HC-SR04+, AJ-SR04M - Ultrasonic distance sensor
 *
 * Lbreria especial con fines de medicion de nivel: (Alfonso Aguirre 01/2022)
 * Hay 2 parametros hasta ahora:
 * 1) Distancia de nivel minimo (0%)  : Distancia medida hasta el nivel critico
dado en centimetros.
 * 2) Distancia de nivel maximo (100%): Distancia medida hasta el nivel maximo
de liquido en centimetros.
 * Referencia de Mediciones:
 *                 _
 *                | |    <-------Sensor ultrasónico AJ-SR04: Ubicado
preferiblemente a una distancia prudente de 20cms
 *                /_\            al nivel maximo de agua medible.
 * _______                   ________
 *        |  -------------  | <- MaxLevel: Distancia en cms de nivel maximo.( No
menos de MIN_SENSOR_DISTANCE )
 *        |                 |
 *        |                 |
 *        |                 |
 *        |                 |
 *        |                 |
 *        |  -------------  | <- MinLevel: Distancia cmd de nivel mínimo. ( No
mas de SR04_MAX_SENSOR_DISTANCE )
 *        |                 |
 *        |_________________|
 *
 * - TANQUE CON FUNCION ADICIONAL DE CONTROL RIEGO DE JARDIN ( O UN COMANDO
ESPECIAL )
\*********************************************************************************************************************************/

// Variables del main:
uint32_t Timer = 0;
uint8_t levelState = TS_IDLE;
uint8_t count = 0;
uint8_t lastCmdState = 0;
uint8_t vslsState = 0;

bool laststate_hls =
    true; // En caso de Reset, asumir que no hay alto nivel en el tanque.
bool laststate_vsOpen;
bool laststate_vsClosed;
bool dataUpdated;

// Supervisión de Bomba de Llenado:
bool isPumpOnline = false;
bool isPumpRunning = false;
bool isPumpFail = false;
uint32_t lastPumpPollTime = 0;
const uint32_t PUMP_POLL_INTERVAL_MS = 3000; // Sondeo cada 3 segundos

// Variables para reanudación segura de llenado tras reinicio / corte de AC:
// (La supervisión de 60s en IOMonitor valida flujo de bomba o alza de nivel
// +0.5% inmediatamente después de reabrir SOV1 al arranque, evitando que el
// PressControl detenga la bomba mientras el ESP32 reconecta WiFi.)

// Watchdog de seguridad de llenado continuo (40 minutos en ticks de 100ms):
uint32_t fillWatchdogTicks = 0;
const uint32_t FILL_MAX_TICKS = 24000; // 40 min * 60 s * 10 ticks/s

// Temporizador de protección contra falla de agua durante llenado (en ticks de
// 100ms):
uint32_t waterFailTicks = 0;
const double FILL_MIN_LEVEL_RISE_PCT =
    0.5; // Incremento mínimo de nivel (+0.5%) para confirmar trasvase/gravedad
const uint16_t FILL_LEVEL_FALLBACK_MIN_SEG =
    60; // Ventana mínima de 1 minuto para corroborar incremento de nivel
bool fillSupervisionInit = false;
double fillRefLevel = 0.0;

// Estados para la gestión de arranque de bomba al servir agua en Lazo Cerrado:
enum ServicePumpStep {
  SP_IDLE = 0,
  SP_WAIT_VALVE_OPEN, // Esperando que MV01 esté 100% abierta (vslsState ==
                      // VS_OPEN)
  SP_STABILIZING,   // 2 segundos (20 ticks de 100ms) de reposo para inundar la
                    // succión
  SP_PULSING_RESET, // 2 segundos (20 ticks de 100ms) de pulso de Reset
  SP_VERIFYING_RUN, // Hasta 30 segundos (300 ticks de 100ms) esperando marcha
                    // confirmada
  SP_RUNNING,       // Bomba en marcha confirmada (supervisión continua)
  SP_FAIL_ABORT     // Falla o timeout -> Cerrar MV01 y abortar
};

ServicePumpStep servicePumpStep = SP_IDLE;
uint16_t serviceTimer = 0;
uint8_t resetPulseTimer = 0;

// variables asociadas al Sensor de Distancia:
uint8_t SenState = SS_CMD;
uint8_t RxIdx = 0;           // Indice de recepcion serial.
char LBuff[MAX_BUFFER_SIZE]; // Buffer de recepcion serial para mediciones de
                             // distancia.
uint32_t lastCharTime;
const uint32_t eotTimeoutMs =
    5; // IdleTime de 5 ms, durante recepcion via serial.
String DisStr = "";
bool sensorOK = false;
bool vsmotorOn;
uint8_t MinLevel = 147, MaxLevel = 27;
uint16_t distance = 0;
double distanceCm = 0.0;
bool levelSensorFresh = false;
uint32_t lastValidLevelMs = 0;
uint8_t RestTime = 0;
double distCalc = 0.0;
uint8_t hlTime =
    0; // Tiempo para validar sensor de alto nivel en ticks de 100mS.
uint8_t vsTimeSegFin = 0;
uint8_t vsInitTime =
    10; // Retardo de 1 segundo para que la valvula venza la inercia.
uint8_t recircIndex = 0; // Indice de recirculacion activo.
uint16_t vsOperTime = 0;

// Control autónomo de temporización de riego (100% backend, reloj millis()):
bool riegoActive = false;
uint32_t riegoStartMs = 0;
uint32_t riegoDurationMs = 0;
uint16_t riegoTimeRemSeg = 0;

// Leer parametros de tiempo de apertura/cierre:
void GetOperTimeParams() {

  switch (recircIndex) {
  // tiempos de Full apertura/cierre:
  case 0:
    vsTimeSegFin =
        tankSettingsService.readVSOperTime(); // tiempo de operacion 100%
                                              // abierto o cerrado en segundos.
    vsOperTime = 10 * vsTimeSegFin;           // En ticks de 100mS.
    break;
  // tiempos de posicionamiento al 25% de apertura. (partiendo desde valvula
  // cerrada - dirección: abriendo)
  case 1:
    vsTimeSegFin = tankSettingsService.readVSOpenTime25();
    vsOperTime = 10 * vsTimeSegFin; // En ticks de 100mS.
    break;
  // tiempos de posicionamiento al 50% de apertura. (partiendo desde valvula
  // cerrada - dirección: abriendo)
  case 2:
    vsTimeSegFin = tankSettingsService.readVSOpenTime50();
    vsOperTime = 10 * vsTimeSegFin; // En ticks de 100mS.
    break;
  // tiempos de posicionamiento desde el 25% de apertura. (partiendo desde la
  // posicion actual hasta valvula cerrada - dirección: Cerrando.)
  case 3:
    vsTimeSegFin =
        tankSettingsService.readVSOpenTime25() + 1; // corregir si es necesario
    vsOperTime = 10 * vsTimeSegFin;                 // En ticks de 100mS.
    break;
  // tiempos de posicionamiento desde el 50% de apertura. (partiendo desde la
  // posicion actual hasta valvula cerrada - dirección: Cerrando.)
  case 4:
    vsTimeSegFin =
        tankSettingsService.readVSOpenTime50() + 1; // corregir si es necesario
    vsOperTime = 10 * vsTimeSegFin;                 // En ticks de 100mS.
    break;

  // tiempos de posicionamiento desde el 50% de apertura al 25%.
  // (partiendo desde la posicion actual hasta la posicion de 25% - dirección:
  // Cerrando.)
  case 5:
    vsTimeSegFin =
        tankSettingsService.readVSOpenTime50() -
        tankSettingsService.readVSOpenTime25(); // corregir si es necesario
    vsOperTime = 10 * vsTimeSegFin;             // En ticks de 100mS.
    break;

  // tiempos de posicionamiento desde el 25% de apertura al 50%.
  // (partiendo desde la posicion actual hasta la posicion de 50% - dirección:
  // Abriendo.)
  case 6:
    vsTimeSegFin =
        tankSettingsService.readVSOpenTime50() -
        tankSettingsService.readVSOpenTime25(); // corregir si es necesario
    vsOperTime = 10 * vsTimeSegFin;             // En ticks de 100mS.
    break;
  }
}

// Enviar comando HTTP POST a la Bomba para activar/desactivar reset de
// PressControl:
void sendPumpReset(bool reset) {
  if (!WiFi.isConnected())
    return;
  String host = tankSettingsService.readPumpHost();
  if (host.length() == 0)
    return;

  WiFiClient client;
  HTTPClient http;
  http.setTimeout(1000);
  String url = "http://" + host + "/rest/devState";
  http.begin(client, url);
  http.addHeader("Content-Type", "application/json");
  String payload = reset ? "{\"cmd_reset\":true}" : "{\"cmd_reset\":false}";
  int res = http.POST(payload);
  if (res > 0) {
    DiagnosticsService::log("Bomba: POST reset=%d res=%d", reset, res);
  } else {
    DiagnosticsService::log("Bomba: Fallo POST err=%s", http.errorToString(res).c_str());
  }
  http.end();
}

// Sondeo periódico no bloqueante del estado de la Bomba de Llenado:
void pollPumpStatus() {
  if (millis() - lastPumpPollTime < PUMP_POLL_INTERVAL_MS)
    return;
  lastPumpPollTime = millis();

  if (!WiFi.isConnected()) {
    isPumpOnline = false;
    isPumpRunning = false;
    isPumpFail = false;
    return;
  }

  String host = tankSettingsService.readPumpHost();
  if (host.length() == 0) {
    isPumpOnline = false;
    isPumpRunning = false;
    isPumpFail = false;
    return;
  }

  static int pumpFailStreak = 0;
  static bool prevPumpOnline = false;
  static bool prevPumpRunning = false;
  static bool prevPumpFail = false;

  WiFiClient client;
  HTTPClient http;
#ifdef ESP32
  http.setConnectTimeout(400); // Evitar bloqueo del loop si la bomba pierde AC
#endif
  http.setTimeout(400); // 400ms para evitar bloqueo del loop
  String url = "http://" + host + "/rest/devState";
  http.begin(client, url);
  int code = http.GET();

  if (code == 200) {
    DynamicJsonDocument doc(1024);
    DeserializationError err = deserializeJson(doc, http.getString());
    if (!err) {
      pumpFailStreak = 0;
      // 1. Estado de la bomba:
      if (doc.containsKey("pump_running") || doc.containsKey("pump_on")) {
        isPumpOnline = true;
        isPumpRunning =
            (doc["pump_running"] | false) || (doc["pump_on"] | false);
        isPumpFail = doc["pump_fail"] | false;
      } else if (doc.containsKey("state")) {
        int pmpState = doc["state"] | -1;
        isPumpOnline = true;
        // Estado 1 = PS_ON_NO_WF (Marcha normal), Estado 3 = PS_ON_WF (Marcha
        // forzada en prueba/recirculación):
        isPumpRunning = (pmpState == 1 || pmpState == 3);
        isPumpFail = (pmpState == 2 || pmpState == 3);
      } else if (doc.containsKey("pump_online")) {
        isPumpOnline = doc["pump_online"] | false;
        isPumpRunning = doc["pump_running"] | false;
        isPumpFail = doc["pump_fail"] | false;
      }
    } else {
      if (++pumpFailStreak >= 3) {
        isPumpOnline = false;
        isPumpRunning = false;
        isPumpFail = false;
      }
    }
  } else {
    if (++pumpFailStreak >= 3) {
      isPumpOnline = false;
      isPumpRunning = false;
      isPumpFail = false;
    }
  }
  http.end();

  if (isPumpOnline != prevPumpOnline || isPumpRunning != prevPumpRunning ||
      isPumpFail != prevPumpFail) {
    DiagnosticsService::log("Bomba: on=%d run=%d fail=%d (http=%d)",
                            isPumpOnline, isPumpRunning, isPumpFail, code);
    prevPumpOnline = isPumpOnline;
    prevPumpRunning = isPumpRunning;
    prevPumpFail = isPumpFail;
  }
}

// (Reanudación de llenado tras reinicio se ejecuta inmediatamente en setup()
// para evitar que el PressControl apague la bomba por cierre temporal de SOV1;
// la protección de 60s en IOMonitor valida el flujo o alza de nivel +0.5%.)

// Gestión de arranque de bomba en Lazo Cerrado al servir agua a la casa:
void checkAndStartPumpOnService() {
  bool cmdsrv = tankStateService.readCmdServ();

  // Si no se está solicitando servir agua, restablecer máquina de estado
  if (!cmdsrv) {
    if (servicePumpStep == SP_PULSING_RESET) {
      sendPumpReset(false);
    }
    servicePumpStep = SP_IDLE;
    return;
  }

  // Pre-condición: Si la bomba está OFFLINE, verificar si se permite apertura
  // manual de MV01
  bool allowManualMv01 = tankSettingsService.readManualMv01();
  if (!isPumpOnline && !allowManualMv01) {
    DiagnosticsService::log("SRV: Bomba offline y manual no permitido");
    tankStateService.update(
        [&](TankState &state) {
          state.cmdsrv = false;
          state.vsCmnd = false; // CERRAR MV01
          state.vsMotOn = true;
          state.tkstate = TS_IDLE;
          return StateUpdateResult::CHANGED;
        },
        "service");
    servicePumpStep = SP_IDLE;
    return;
  }

  switch (servicePumpStep) {
  case SP_IDLE:
    DiagnosticsService::log("SRV: Iniciando, abriendo MV01");
    servicePumpStep = SP_WAIT_VALVE_OPEN;
    break;

  case SP_WAIT_VALVE_OPEN:
    // Esperar que MV01 esté 100% abierta por fin de carrera
    if (vslsState == VS_OPEN) {
      if (!isPumpOnline) {
        DiagnosticsService::log("SRV: MV01 abierta modo manual");
        servicePumpStep = SP_RUNNING;
        break;
      }
      DiagnosticsService::log("SRV: MV01 abierta, reposo 2s");
      serviceTimer = 20; // 2.0 s (20 ticks de 100ms)
      servicePumpStep = SP_STABILIZING;
    }
    break;

  case SP_STABILIZING:
    if (serviceTimer > 0) {
      serviceTimer--;
    }
    if (serviceTimer == 0) {
      DiagnosticsService::log("SRV: Pulso arranque (RESET ON)");
      sendPumpReset(true);
      resetPulseTimer = 20; // 2.0 s
      servicePumpStep = SP_PULSING_RESET;
    }
    break;

  case SP_PULSING_RESET:
    if (resetPulseTimer > 0) {
      resetPulseTimer--;
    }
    if (resetPulseTimer == 0) {
      sendPumpReset(false);
      DiagnosticsService::log("SRV: Pulso finalizado (RESET OFF)");
      serviceTimer = 300; // 30.0 seg (300 ticks de 100ms)
      servicePumpStep = SP_VERIFYING_RUN;
    }
    break;

  case SP_VERIFYING_RUN:
    if (serviceTimer > 0) {
      serviceTimer--;
    }

    // Si la bomba confirma marcha (state == 1)
    if (isPumpRunning) {
      DiagnosticsService::log("SRV: Bomba en marcha confirmada");
      servicePumpStep = SP_RUNNING;
      break;
    }

    // Si vence el tiempo o la bomba no arranca, mantenemos MV01 abierta para
    // suministro por gravedad/booster
    if (serviceTimer == 0 || !isPumpOnline) {
      DiagnosticsService::log("SRV: Fin sync, MV01 abierta");
      servicePumpStep = SP_RUNNING;
    }
    break;

  case SP_RUNNING:
    // Servicio activo suministrando a la casa con MV01 abierta
    break;

  case SP_FAIL_ABORT:
    // Auto-cierre de MV01 solo si el usuario cancela servicio
    servicePumpStep = SP_IDLE;
    break;
  }
}

// Control autónomo de temporización de riego (100% backend, independiente de
// WiFi, MQTT, HTTP o WebSocket y basado en reloj monotónico millis()):
void processIrrigationTimer() {
  bool cmdRieg = tankStateService.readCmdRieg();
  uint32_t nowMs = millis();

  if (cmdRieg) {
    if (!riegoActive) {
      // Flanco de inicio de riego: cargar duración validada (1..MAX_TANK_RIEG_TIME min)
      uint8_t mins = tankSettingsService.readRiegTime();
      riegoDurationMs = (uint32_t)mins * 60000UL;
      riegoStartMs = nowMs;
      riegoActive = true;
      riegoTimeRemSeg = (uint16_t)mins * 60;
      tankStateService.setTimeRemSilent(riegoTimeRemSeg);
      DiagnosticsService::log("RIEGO: Iniciado por %u min (%u s)", mins,
                              riegoTimeRemSeg);
    } else {
      // Garantía de tope máximo absoluto en caso de corrupción de memoria
      const uint32_t hardMaxMs = (uint32_t)MAX_TANK_RIEG_TIME * 60000UL;
      if (riegoDurationMs == 0 || riegoDurationMs > hardMaxMs) {
        riegoDurationMs = hardMaxMs;
      }

      uint32_t elapsedMs = nowMs - riegoStartMs;
      if (elapsedMs >= riegoDurationMs) {
        // Corte inmediato a nivel de hardware (fail-safe) antes de actualizar estado
        digitalWrite(tankStateService._pinSOV2, OUT_OFF);
        riegoActive = false;
        riegoTimeRemSeg = 0;
        DiagnosticsService::log("RIEGO: Tiempo cumplido (%lu s). SOV2 OFF",
                                (unsigned long)(elapsedMs / 1000UL));
        tankStateService.update(
            [&](TankState &state) {
              state.cmdrieg = false;
              state.sov2On = false;
              state.time_rem = 0;
              state.onIOUpdated(state);
              return StateUpdateResult::CHANGED;
            },
            "riego_timeout");
      } else {
        uint32_t remMs = riegoDurationMs - elapsedMs;
        uint16_t remSeg = (uint16_t)((remMs + 999UL) / 1000UL);
        if (remSeg != riegoTimeRemSeg) {
          riegoTimeRemSeg = remSeg;
          tankStateService.setTimeRemSilent(riegoTimeRemSeg);
        }
      }
    }
  } else {
    if (riegoActive) {
      DiagnosticsService::log("RIEGO: Detenido manualmente (restaban %u s)",
                              riegoTimeRemSeg);
      riegoActive = false;
      digitalWrite(tankStateService._pinSOV2, OUT_OFF);
    }
    uint16_t configuredSeg = (uint16_t)tankSettingsService.readRiegTime() * 60;
    if (riegoTimeRemSeg != configuredSeg) {
      riegoTimeRemSeg = configuredSeg;
      tankStateService.setTimeRemSilent(riegoTimeRemSeg);
    }
  }
}

// Monitoreo de Sensores del Tanque: (originId = "tank")
// Esta tarea se ejecuta periódicamente cada 100mS.
void IOMonitor(boolean forceUpdate) {
  bool hls_tempState;

  // Leer estado actual del sensor de alto nivel y validar cuando el tanque este
  // lleno para temporizar el cambio de estado Leer  Sensor de Alto nivel.
  // (usando la bandera de contacto normalmente abierto o cerrado)
  hls_tempState = digitalRead(tankStateService._pinHLS) ^
                  tankSettingsService.readHLS_InvFlag();

  // Hay alto nivel validado?
  if (!hls_tempState) {
    if (++hlTime == SENSOR_HLD_VALID_TIME) {
      if (laststate_hls) {
        DiagnosticsService::log("HLS: Alto nivel validado (5s) -> LLENO");
        if (digitalRead(tankStateService._pinSOV1)) {
          setNvLastCutReason("Sensor HLS (Tanque lleno)");
        }
      }
      laststate_hls = hls_tempState; // Leer estado de Alto nivel.(TANQUE LLENO)
    }
  } else {
    hlTime = 0;
    laststate_hls = hls_tempState; // Leer estado de Alto nivel. (NORMAL)
  }

  // Estado funcional del sensor de nivel (0: Lleno/HLS activo, 1:
  // Disponible/HLS normal):
  levelState = laststate_hls ? 1 : 0;

  // Estado de limitswitches de valvula motorizada:
  laststate_vsOpen = !digitalRead(
      tankStateService._pinMV01_SW_OPEN); // Limitswitch de valvula abierta
                                          // (Activo Cerrado).
  laststate_vsClosed = !digitalRead(
      tankStateService._pinMV01_SW_CLOSE); // Limitswitch de valvula cerrada
                                           // (Activo Cerrado).
  vslsState =
      laststate_vsOpen + 2 * laststate_vsClosed; // Calcular estado funcional de
                                                 // valvula de servicio.

  // --------------------------------------------------------------------------------------------
  //  Control de accionamiento durante la operacion de valvula motorizada
  //  abriendo o cerrando. con control de apertura parcial para obtener 2
  //  valores de recirculación: 25 y 50% durante la purga de la linea de succión
  //  agua de cuidad, para poder cebar la bomba de llenado.
  // --------------------------------------------------------------------------------------------
  switch (vslsState) {
  // Valvula Abierta:
  case VS_OPEN:
  // Valvula cerrada:
  case VS_CLOSED:
    GetOperTimeParams();
    // retardo de 1 seg. para vencer la inercia de la valvula.
    if ((vsInitTime > 0) && (--vsInitTime == 0)) {
      // Detener motor.
      vsmotorOn = false;
    }
    break;
  // valvula se mueve...
  default:
    // Actualizar siempre y cuando el motor este activo.
    if (vsmotorOn) {
      // recargar tiempo de vencer la inercia cuando la valvula esta
      // completamente abierta o cerrada.
      vsInitTime = 10;
      // un tick menos...
      --vsOperTime == 0;
      // ya paso un segundo?
      if (vsOperTime % 10 == 0) {
        // un segundo menos..
        vsTimeSegFin--;

        // tiempo de operación alcanzado? (a veces restamos hasta un valor menor
        // a cero y por ser uint8_t lleva 255)
        if ((vsTimeSegFin == 0) || (vsTimeSegFin == 255)) {
          // Detener motor.
          vsmotorOn = false;
          // Cargar tiempo luego de llegar a la posicion deseada:
          GetOperTimeParams();
        }
      }
    }
  }
  // ----------------------------------------------------------------------------------------
  // checkAndStartPumpOnService(); // Deshabilitado para control operativo
  // directo
  // ----------------------------------------------------------------------------------------

  // ----------------------------------------------------------------------------------------
  // Supervisión y Protección de Llenado (Flujo Bomba + Respaldo Nivel +0.5%):
  // ----------------------------------------------------------------------------------------
  bool isFillingActive = digitalRead(tankStateService._pinSOV1);
  if (isFillingActive) {
    // La protección contra falta de agua SOLO aplica a LLENADO ORDINARIO.
    // Durante RECIRCULACIÓN (purga o cebado con MV01 al 25% o 50%), la
    // protección se INHIBE totalmente para no cancelar el cebado.
    bool isRecircActive =
        tankStateService.isRecirculating() || (recircIndex > 0);

    if (!fillSupervisionInit) {
      fillRefLevel = distCalc;
      fillSupervisionInit = true;
    }

    // Escenario 1: Bomba de llenado online, en marcha y sin falla de agua
    // (flujo positivo confirmado por el supervisor hidráulico).
    bool pumpFlowConfirmed = isPumpOnline && isPumpRunning && !isPumpFail;

    if (isRecircActive || pumpFlowConfirmed) {
      // Flujo confirmado por bomba o maniobra de recirculación: inhibir corte
      waterFailTicks = 0;
      fillRefLevel = distCalc;
    } else {
      // Escenarios 2 y 3: Sin flujo confirmado por bomba (offline por falla de
      // AC, detenida o con falla de agua). Validar respaldo por incremento real
      // de nivel ultrasónico (>= +0.5%) para permitir trasvase desde techo/patio.
      bool sensorRecent =
          levelSensorFresh && (millis() - lastValidLevelMs < 20000UL);

      if (sensorRecent && (distCalc >= fillRefLevel + FILL_MIN_LEVEL_RISE_PCT)) {
        DiagnosticsService::log("LLENADO: Trasvase OK (+%.1f%% -> %.1f%%)",
                                distCalc - fillRefLevel, distCalc);
        fillRefLevel = distCalc;
        waterFailTicks = 0;
      } else {
        waterFailTicks++;
        uint16_t failWindowSeg = tankSettingsService.readWaterFailTime();
        if (failWindowSeg < FILL_LEVEL_FALLBACK_MIN_SEG) {
          failWindowSeg = FILL_LEVEL_FALLBACK_MIN_SEG;
        }
        uint32_t maxWaterFailTicks =
            (uint32_t)failWindowSeg * 10; // Ticks de 100ms

        // Alarma periódica cada 5 segundos:
        if (waterFailTicks % 50 == 0) {
          DiagnosticsService::log(
              "ALARMA: Sin flujo(o=%d r=%d f=%d %.1f%%) %u/%us", isPumpOnline,
              isPumpRunning, isPumpFail, distCalc, waterFailTicks / 10,
              failWindowSeg);
        }

        if (waterFailTicks >= maxWaterFailTicks) {
          const char *cutReason =
              !isPumpOnline ? "Bomba offline (AC) sin alza nivel"
              : isPumpFail  ? "Falla agua bomba sin alza nivel"
                            : "Bomba detenida sin alza nivel";
          DiagnosticsService::log("PROTECCION: %s (%us) SOV1 OFF", cutReason,
                                  failWindowSeg);
          setNvLastCutReason(cutReason);
          tankStateService.update(
              [&](TankState &state) {
                state.cmdfill = false;
                state.sov1On = false;
                state.tkstate = TS_IDLE;
                return StateUpdateResult::CHANGED;
              },
              "water_fail_protection");
          waterFailTicks = 0;
          fillSupervisionInit = false;
        }
      }
    }

    // Watchdog general de seguridad absoluta de llenado continuo (40 min máx
    // para proteger contra fugas):
    if (++fillWatchdogTicks >= FILL_MAX_TICKS) {
      DiagnosticsService::log("WATCHDOG: Llenado 40m excedido. SOV1 OFF");
      setNvLastCutReason("Watchdog 40m excedido");
      tankStateService.update(
          [&](TankState &state) {
            state.cmdfill = false;
            state.sov1On = false;
            state.tkstate = TS_IDLE;
            return StateUpdateResult::CHANGED;
          },
          "watchdog");
      fillWatchdogTicks = 0;
      fillSupervisionInit = false;
    }
  } else {
    waterFailTicks = 0;
    fillWatchdogTicks = 0;
    fillSupervisionInit = false;
  }

  // Actualizar estado del backend de forma autónoma (independiente de WiFi).
  // MqttPub y WebSocketTx verifican internamente su conectividad antes de enviar.
  // Calcular estado efectivo de válvula de servicio:
  uint8_t effectiveVsState = vslsState;
  if (vslsState == VS_MOVING && !vsmotorOn &&
      (recircIndex > 0 || tankStateService.isRecirculating())) {
    effectiveVsState = VS_RECIRC; // 4: Apertura parcial fija de recirculación
  }

  tankStateService.update(
      [&](TankState &state) {
        static uint8_t lastReportedState = 255;
        static uint8_t lastReportedVsState = 255;
        static uint8_t lastReportedLevelState = 255;
        static bool lastReportedSov1 = false;
        static bool lastReportedSov2 = false;
        static bool lastReportedVsMot = false;
        static bool lastReportedCmdFill = false;
        static bool lastReportedCmdRieg = false;
        static bool lastReportedPumpOnline = false;
        static bool lastReportedPumpRunning = false;
        static bool lastReportedPumpFail = false;

        // Detección estricta de cambios reales (evita ráfagas y spam continuo
        // de MQTT/WS):
        bool levelStateChanged = (levelState != lastReportedLevelState);
        bool analogChanged =
            (fabs(distCalc - state.Level) >=
             1.0); // Banda muerta de 1.0% para ruido ultrasónico
        bool vsStateChanged = (effectiveVsState != lastReportedVsState);
        bool cmdFillChanged = (state.cmdfill != lastReportedCmdFill);
        bool cmdRiegChanged = (state.cmdrieg != lastReportedCmdRieg);
        bool valveChanged = (state.sov1On != lastReportedSov1 ||
                             state.sov2On != lastReportedSov2 ||
                             vsmotorOn != lastReportedVsMot);
        bool pumpChanged = (isPumpOnline != lastReportedPumpOnline ||
                            isPumpRunning != lastReportedPumpRunning ||
                            isPumpFail != lastReportedPumpFail);

        if (!forceUpdate && !levelStateChanged && !analogChanged &&
            !vsStateChanged && !cmdFillChanged && !cmdRiegChanged &&
            !valveChanged && !pumpChanged &&
            (state.tkstate == lastReportedState)) {
          dataUpdated = false;
          return StateUpdateResult::UNCHANGED; // Cero paquetes si el hardware
                                               // no cambia
        }

        if (state.cmdfill != lastReportedCmdFill) {
          setNvFillingFlag(state.cmdfill);
        }

        state.swhlvlOn = laststate_hls;
        state.Level = distCalc;
        state.levelstate = levelState;
        state.vsState = effectiveVsState;
        state.time_rem = riegoTimeRemSeg;
        state.time_vsoper = vsTimeSegFin;
        state.vsMotOn = vsmotorOn;
        state.pump_online = isPumpOnline;
        state.pump_running = isPumpRunning;
        state.pump_fail = isPumpFail;
        state.dataupdate = false;
        state.onIOUpdated(state);

        // Guardar snapshot de estados reportados:
        lastReportedState = state.tkstate;
        lastReportedVsState = state.vsState;
        lastReportedLevelState = levelState;
        lastReportedSov1 = state.sov1On;
        lastReportedSov2 = state.sov2On;
        lastReportedVsMot = vsmotorOn;
        lastReportedCmdFill = state.cmdfill;
        lastReportedCmdRieg = state.cmdrieg;
        lastReportedPumpOnline = isPumpOnline;
        lastReportedPumpRunning = isPumpRunning;
        lastReportedPumpFail = isPumpFail;
        dataUpdated = true;
        return StateUpdateResult::CHANGED;
      },
      "tank");
}

// Message reading from sensor using RS232/RS485:
bool GetSensorData() {
  if (sensor.available() > 0) {
    RxIdx = 0;
    lastCharTime = millis();

    while ((RxIdx < MAX_BUFFER_SIZE - 1) &&
           ((sensor.available() > 0) ||
            (millis() - lastCharTime < eotTimeoutMs))) {
      if (sensor.available() > 0) {
        LBuff[RxIdx++] = sensor.read();
        lastCharTime = millis();
      }
    }

    // Drenar cualquier byte sobrante para evitar desbordamiento de LBuff
    while (sensor.available() > 0) {
      sensor.read();
    }

    LBuff[RxIdx] = 0;
    RxIdx = 0;
    return true;
  }

  return false;
}

// Medición de Nivel ultrasónico utilizando el sensor AJ-SR04M
void LevelMeasure() {
  static bool dataOK;
  uint16_t chksum;

  switch (SenState) {
  // Enviar comando al sensor:
  case SS_CMD:
    sensor.flush(); // Limpiar residuos anteriores
    sensor.write(0x55);
    SenState = SS_READ;
    break;

  // Proceso de lectura en ASCII del valor de distancia:
  case SS_READ:
    dataOK = GetSensorData();
    distance = 0;
    if (!dataOK) {
      RestTime = 0;
      SenState = SS_REST;
    } else {
      SenState = SS_CALC;
    }
    break;

  // Calculo de distancia.
  case SS_CALC:
#ifndef BINARY_DATA
    // Inicio de mensaje correcto?
    if (dataOK && SensorMsg.startsWith("GAP=")) {
      // Extraer nivel en milimetros desde el sensor:
      DisStr = SensorMsg.substring(4, 8);
      if (DisStr.length() == 4) {
        distance = DisStr.toInt(); // Leer valor numerico de distancia en mm.
        distance = distance / 10;  // Convertir en cms.
      }
    } else if (SensorMsg == "") {
      sensorOK = false;
    }
    SenState = SS_LEVEL;
#else
    if (dataOK) {
      uint16_t distanceMm =
          ((uint16_t)(uint8_t)LBuff[1] << 8) | (uint8_t)LBuff[2];
      chksum = (uint8_t)LBuff[0] + (uint8_t)LBuff[1] + (uint8_t)LBuff[2];
      dataOK = ((chksum & 0xFF) == (uint8_t)LBuff[3]);
      distance = distanceMm / 10;     // cm enteros (compatibilidad)
      distanceCm = distanceMm / 10.0; // resolución en mm (0.1 cm)
      SenState = SS_LEVEL;
    } else {
      RestTime = 0;
      SenState = SS_REST;
    }
#endif
    break;

  // Medición de Nivel:
  case SS_LEVEL:
    if ((distanceCm > 0.0) && dataOK) { // Data valida?
      // Leer configuración de alturas de tanque:
      MaxLevel = tankSettingsService.readMax(); // Distancia de nivel máximo.
      MinLevel = tankSettingsService.readMin(); // Distancia de nivel mínimo.

      if (MinLevel > MaxLevel) {
        double rawCalc = (MinLevel - distanceCm) * 100.0 / (MinLevel - MaxLevel);
        if (rawCalc < 0.0)
          rawCalc = 0.0;
        if (rawCalc > 100.0)
          rawCalc = 100.0;
        distCalc = round(rawCalc * 10.0) / 10.0; // Redondear a 1 decimal
        lastValidLevelMs = millis();
        levelSensorFresh = true;
      }
    }
    RestTime = 0;
    SenState = SS_REST;
    sensor.flush();
    break;

  // Período de descanso:
  case SS_REST:
    if (++RestTime == 10)
      SenState = SS_CMD; // Volver a disparar en el siguiente ciclo
    break;
  }
}

void setup() {
#ifdef ESP32
  esp_err_t nvs_err = nvs_flash_init();
  if (nvs_err == ESP_ERR_NVS_NO_FREE_PAGES ||
      nvs_err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    nvs_flash_erase();
    nvs_flash_init();
  }
#endif

  // Inicializar puerto serial de sensor de nivel:
#if defined(ESP32)
  Serial1.begin(SENSOR_BAUD_RATE, SERIAL_8N1, SS_RX, SS_TX);
#else
  sensor.begin(SENSOR_BAUD_RATE);
#endif
  sensor.setTimeout(500);

  // Iniciar framework del proyecto
  esp8266React.begin();

  // Carga inicial de settings del tanque:
  tankStateService.begin(); // Servicio de Control del Tanque de Agua.
  tankSettingsService.begin(); // Iniciar servicio de configuración del tanque.
  tankMqttSettingsService.begin(); // Iniciar servicio MQTT del tanque. ( Telemetría y Control )

  // Iniciar servicio de diagnóstico remoto web:
  diagnosticsService.begin();
  uint32_t bootCount = incrementNvBootCount();
  String lastCut = getNvLastCutReason();
#ifdef ESP32
  DiagnosticsService::log("Boot #%lu ESP32 (reason %d)",
                          (unsigned long)bootCount, (int)esp_reset_reason());
#else
  DiagnosticsService::log("Boot #%lu ESP8266", (unsigned long)bootCount);
#endif
  DiagnosticsService::log("Ultimo corte NV: %s", lastCut.c_str());

  // leer tiempo de operacion 100% abierto o cerrado en segundos.
  vsTimeSegFin = tankSettingsService.readVSOperTime();
  riegoTimeRemSeg = (uint16_t)tankSettingsService.readRiegTime() * 60;
  tankStateService.setTimeRemSilent(riegoTimeRemSeg);

  // Manejador de cambios de estado del Sistema:
  update_handler_id_t myUpdateHandler =
      tankStateService.addUpdateHandler([&](const String &originId) {
        static bool prevCmdFill = false;
        bool curCmdFill = tankStateService.readCmdFill();
        if (curCmdFill != prevCmdFill) {
          DiagnosticsService::log("FILL %s (origen: %s)",
                                  curCmdFill ? "ON" : "OFF", originId.c_str());
          if (!curCmdFill && originId != "water_fail_protection" &&
              originId != "watchdog" && originId != "tank") {
            String reason = "Comando " + originId;
            queueNvLastCutReason(reason.c_str());
          }
          prevCmdFill = curCmdFill;
        }
        // Si se ha cambiado algo desde la web....
        if (originId.startsWith("websocket")) {
          recircIndex = tankStateService.readRecIndex();
          vsmotorOn = digitalRead(tankStateService._pinMV01_ON);
          DiagnosticsService::log("WS: rec=%d mot=%d", recircIndex, vsmotorOn);
          GetOperTimeParams();
        }
      });

  // Iniciar WebServer y WebSocket server.
  server.begin();

  // Comprobar si antes de falla de AC o reinicio el tanque estaba llenándose:
  // Reabrir SOV1 de inmediato (si el tanque no está lleno por HLS) para que el
  // PressControl mantenga o reactive la bomba; la protección de 60s en
  // IOMonitor verificará flujo de bomba o alza de nivel (+0.5%).
  bool wasFilling = getNvFillingFlag();
  if (wasFilling) {
    bool isNormalLevel = digitalRead(tankStateService._pinHLS) ^
                         tankSettingsService.readHLS_InvFlag();
    if (isNormalLevel) {
      DiagnosticsService::log("INICIO: NV activo -> Reanudando llenado (SOV1 ON)");
      laststate_hls = true;
      levelState = 1;
      tankStateService.update(
          [&](TankState &state) {
            state.swhlvlOn = true;
            state.levelstate = 1;
            state.cmdfill = true;
            state.sov1On = true;
            state.tkstate = TS_FILL;
            return StateUpdateResult::CHANGED;
          },
          "nv_boot_recovery");
    } else {
      DiagnosticsService::log("INICIO: Tanque lleno (HLS), anular reanudacion");
      setNvFillingFlag(false);
    }
  }

  // Arrancar timer de muestreo de sensores.
  Timer = millis();
}

void loop() {
  // run the framework's loop function
  esp8266React.loop();

  // Escritura diferida y segura en NVS desde loop() (nunca en AsyncTCP):
  if (pendingNvCutWrite) {
    pendingNvCutWrite = false;
    setNvLastCutReason(pendingNvCutBuf);
  }

  // Sondeo asíncrono no bloqueante de la bomba de llenado (cada 3 s):
  pollPumpStatus();

  // Temporizador autónomo de riego (100% backend, reloj real millis()):
  processIrrigationTimer();

  // Muestreo de Sensores cada 100mS y se reporta si y solo si hay algun cambio:
  if (millis() - Timer >= 100) {
    Timer = millis();
    IOMonitor(false);
    if (++count == 5) {
      LevelMeasure();
      count = 0;
    }
  }
}
