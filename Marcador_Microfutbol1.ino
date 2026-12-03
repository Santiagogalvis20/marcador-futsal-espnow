/*
  MARCADOR DE MICROFUTBOL ESP-NOW (RECEPTOR)
  Placa: ESP32 (WROOM-32)

  Puente MODE_BLU (GPIO 19):
    Sin puentear      -> funcionan los LDR y el control remoto
    Puenteado a GND   -> SOLO control remoto ESP-NOW (LDR desactivados)

  Comandos por ESP-NOW:
    'a' -> gol equipo A
    'b' -> gol equipo B
    'd' -> anula el ULTIMO gol marcado
    'f' -> reinicia TODO (goles y faltas)
    'c' -> falta equipo A
    'e' -> falta equipo B
    'g' -> anula la ULTIMA falta marcada
    'h' -> borra solo las faltas (cambio de tiempo)

  Doble toque en el control (dos veces seguidas, rapido):
    A, A         -> falta equipo A
    B, B         -> falta equipo B
    menos, menos -> anula la ULTIMA falta

  Pulsadores en el marcador (entre el pin y GND):
    GPIO 32 -> falta equipo A
    GPIO 14 -> falta equipo B
    GPIO 17 -> toque corto: anula la ultima falta
               sostenido 2 s: borra solo las faltas

  Luces de abajo (6 por equipo):
    1 a 4 faltas  -> amarillo fijo
    5 o mas       -> rojo parpadeando y alarma (tiro libre)

  LDR:
    Tapar entre 0,5 y 3 s y soltar -> gol de ese equipo
    Tapar 3 s o mas (cualquiera)   -> anula el ULTIMO gol marcado
*/

/* ================= LIBRERIAS ================= */
#include <Adafruit_NeoPixel.h>
#include <WiFi.h>
#include <esp_now.h>

/* ================= PINES ================= */
#define LED_PIN_PUNTOS    18
#define NUM_LEDS_PUNTOS   28
#define LED_PIN_GAMES     13    // faltas: 6 A + 6 B
#define NUM_LEDS_GAMES    12

#define LDR_A 35
#define LDR_B 33

#define BTN_BRIGHT 23
#define BUZZER_PIN 3
#define MODE_BLU   19           // GND = solo control remoto

#define BTN_FALTA_A  32
#define BTN_FALTA_B  14
#define BTN_CORREGIR 17

#define FALTAS_TIRO_LIBRE 5
#define MAX_FALTAS        99
#define BORRAR_TIEMPO     2000  // ms sosteniendo CORREGIR para borrar faltas

#define DOBLE_TOQUE 600         // ms maximos entre los dos toques
#define REBOTE      80          // ms: un repetido mas rapido se ignora

#define SUMA_TIEMPO  500        // ms tapando el LDR para marcar gol
#define RESTA_TIEMPO 3000       // ms tapando el LDR para anular gol

#define MAX_GOLES 99

/* ================= LEDS ================= */
Adafruit_NeoPixel stripPuntos(NUM_LEDS_PUNTOS, LED_PIN_PUNTOS, NEO_GRB + NEO_KHZ800);
Adafruit_NeoPixel stripGames(NUM_LEDS_GAMES, LED_PIN_GAMES, NEO_GRB + NEO_KHZ800);

/* ================= MARCADOR ================= */
int golesA = 0;
int golesB = 0;

// Historial de goles en orden, para anular siempre el ultimo
char historial[MAX_GOLES * 2];
int totalHistorial = 0;

/* ================= FALTAS ================= */
int faltasA = 0;
int faltasB = 0;
char historialFaltas[MAX_FALTAS * 2];
int totalFaltas = 0;
bool parpadeo = true;
unsigned long tiempoParpadeo = 0;

struct Pulsador {
  int pin;
  bool estable;                 // ultimo estado ya filtrado
  bool lectura;                 // ultima lectura directa
  bool atendido;                // pulsacion larga ya ejecutada
  unsigned long cambio;
  unsigned long inicio;
};

Pulsador btnFaltaA   = {BTN_FALTA_A,  HIGH, HIGH, false, 0, 0};
Pulsador btnFaltaB   = {BTN_FALTA_B,  HIGH, HIGH, false, 0, 0};
Pulsador btnCorregir = {BTN_CORREGIR, HIGH, HIGH, false, 0, 0};

/* ================= ESP-NOW ================= */
struct Comando {
  char letra;
  unsigned long hora;           // momento en que llego
};

QueueHandle_t colaComandos;
Comando pendiente = {0, 0};     // toque esperando un posible segundo toque

/* ================= LDR ================= */
struct SensorLDR {
  int pin;
  int umbral;
  char equipo;
  bool tapado;
  bool atendido;                // true = esta tapada ya no suma ni resta
  unsigned long inicio;
};

SensorLDR sensorA = {LDR_A, 3800, 'a', false, false, 0};
SensorLDR sensorB = {LDR_B, 3800, 'b', false, false, 0};

bool ldrCalibrados = false;

/* ================= BRILLO ================= */
int brilloIndex = 0;
int nivelesBrillo[4] = {50, 255, 180, 15};
bool btnEstadoAnterior = HIGH;

/* ================= 7 SEGMENTOS ================= */
const bool digitSegments[10][7] = {
  {1,1,1,0,1,1,1},  // 0
  {0,0,1,0,0,0,1},  // 1
  {0,1,1,1,1,1,0},  // 2
  {0,1,1,1,0,1,1},  // 3
  {1,0,1,1,0,0,1},  // 4
  {1,1,0,1,0,1,1},  // 5
  {1,0,0,1,1,1,1},  // 6
  {0,1,1,0,0,0,1},  // 7
  {1,1,1,1,1,1,1},  // 8
  {1,1,1,1,0,0,1}   // 9
};

void mostrarFaltas();

/* ================= SONIDO ================= */
void beep(int t) {
  digitalWrite(BUZZER_PIN, HIGH);
  delay(t);
  digitalWrite(BUZZER_PIN, LOW);
}

/* ================= PANTALLA ================= */
void mostrarDigito(int digito, int offset, uint32_t color) {
  for (int s = 0; s < 7; s++) {
    stripPuntos.setPixelColor(offset + s, digitSegments[digito][s] ? color : 0);
  }
}

void mostrarMarcador() {
  stripPuntos.clear();

  uint32_t colorA = stripPuntos.Color(255, 0, 0);  // A: Rojo
  uint32_t colorB = stripPuntos.Color(0, 255, 0);  // B: Verde

  mostrarDigito(golesA / 10, 0,  colorA);
  mostrarDigito(golesA % 10, 7,  colorA);
  mostrarDigito(golesB / 10, 14, colorB);
  mostrarDigito(golesB % 10, 21, colorB);

  stripPuntos.show();
}

/* ================= GOLES ================= */
void marcarGol(char equipo) {
  int &goles = (equipo == 'a') ? golesA : golesB;
  if (goles >= MAX_GOLES) return;

  goles++;
  historial[totalHistorial++] = equipo;
  mostrarMarcador();
  beep(300);
}

void anularUltimoGol() {
  if (totalHistorial == 0) {      // no hay goles que anular
    beep(600);
    return;
  }

  char equipo = historial[--totalHistorial];
  if (equipo == 'a') golesA--;
  else               golesB--;

  mostrarMarcador();
  beep(100); delay(100); beep(100); delay(100); beep(100);
}

void reiniciarPartido() {
  golesA = 0;
  golesB = 0;
  totalHistorial = 0;
  faltasA = 0;
  faltasB = 0;
  totalFaltas = 0;
  mostrarMarcador();
  mostrarFaltas();
  beep(200); delay(100); beep(100); delay(100); beep(100);
}

/* ================= FALTAS ================= */
void pintarEquipo(int faltas, int primerLed) {
  bool tiroLibre = faltas >= FALTAS_TIRO_LIBRE;
  uint32_t color = tiroLibre ? stripGames.Color(255, 0, 0)
                             : stripGames.Color(255, 180, 0);

  for (int i = 0; i < 6; i++) {
    bool encendido = i < faltas && (!tiroLibre || parpadeo);
    stripGames.setPixelColor(primerLed + i, encendido ? color : 0);
  }
}

void mostrarFaltas() {
  pintarEquipo(faltasA, 0);
  pintarEquipo(faltasB, 6);
  stripGames.show();
}

void actualizarParpadeo() {
  if (millis() - tiempoParpadeo >= 400) {
    tiempoParpadeo = millis();
    parpadeo = !parpadeo;
    mostrarFaltas();
  }
}

void marcarFalta(char equipo) {
  int &faltas = (equipo == 'a') ? faltasA : faltasB;
  if (faltas >= MAX_FALTAS) return;

  faltas++;
  historialFaltas[totalFaltas++] = equipo;
  parpadeo = true;
  tiempoParpadeo = millis();
  mostrarFaltas();

  if (faltas >= FALTAS_TIRO_LIBRE) beep(1000);   // tiro libre
  else beep(80);
}

void anularUltimaFalta() {
  if (totalFaltas == 0) {
    beep(600);
    return;
  }

  char equipo = historialFaltas[--totalFaltas];
  if (equipo == 'a') faltasA--;
  else               faltasB--;

  mostrarFaltas();
  beep(100); delay(100); beep(100);
}

void borrarFaltas() {
  faltasA = 0;
  faltasB = 0;
  totalFaltas = 0;
  mostrarFaltas();
  beep(200); delay(100); beep(200);
}

/* ================= PULSADORES ================= */
// Devuelve 1 al presionar y 2 al soltar (con filtro antirrebote)
int leerPulsador(Pulsador &p) {
  bool ahora = digitalRead(p.pin);
  if (ahora != p.lectura) {
    p.lectura = ahora;
    p.cambio = millis();
  }
  if (millis() - p.cambio < 30 || ahora == p.estable) return 0;

  p.estable = ahora;
  if (ahora == LOW) {
    p.inicio = millis();
    p.atendido = false;
    return 1;
  }
  return 2;
}

void leerPulsadoresFaltas() {
  if (leerPulsador(btnFaltaA) == 1) marcarFalta('a');
  if (leerPulsador(btnFaltaB) == 1) marcarFalta('b');

  int evento = leerPulsador(btnCorregir);
  if (btnCorregir.estable == LOW && !btnCorregir.atendido &&
      millis() - btnCorregir.inicio >= BORRAR_TIEMPO) {
    btnCorregir.atendido = true;
    borrarFaltas();
  }
  if (evento == 2 && !btnCorregir.atendido) anularUltimaFalta();
}

/* ================= RECEPCION ESP-NOW ================= */
// Solo guarda el comando; se atiende en el loop()
void OnDataRecv(const esp_now_recv_info_t *info, const uint8_t *incomingData, int len) {
  if (len < 1) return;
  Comando cmd = {(char)incomingData[0], millis()};
  xQueueSend(colaComandos, &cmd, 0);
}

void toqueSimple(char letra) {
  if (letra == 'd') anularUltimoGol();
  else              marcarGol(letra);
}

void toqueDoble(char letra) {
  if (letra == 'd') anularUltimaFalta();
  else              marcarFalta(letra);
}

void resolverPendiente() {
  if (pendiente.letra == 0) return;
  char letra = pendiente.letra;
  pendiente.letra = 0;
  toqueSimple(letra);
}

void atenderControl() {
  Comando cmd;
  while (xQueueReceive(colaComandos, &cmd, 0) == pdTRUE) {
    if (cmd.letra == pendiente.letra && cmd.hora - pendiente.hora <= DOBLE_TOQUE) {
      if (cmd.hora - pendiente.hora < REBOTE) continue;
      pendiente.letra = 0;
      toqueDoble(cmd.letra);
      continue;
    }

    resolverPendiente();        // llego otra cosa: el toque anterior era simple

    switch (cmd.letra) {
      case 'a':
      case 'b':
      case 'd':
        pendiente = cmd;
        beep(30);               // aviso de toque recibido
        break;
      case 'f': reiniciarPartido();  break;
      case 'c': marcarFalta('a');    break;
      case 'e': marcarFalta('b');    break;
      case 'g': anularUltimaFalta(); break;
      case 'h': borrarFaltas();      break;
    }
  }

  if (pendiente.letra != 0 && millis() - pendiente.hora > DOBLE_TOQUE) {
    resolverPendiente();
  }
}

/* ================= CALIBRACION ================= */
// No tapar los LDR mientras calibra
int calibrarSensor(int pin, int primerLed, uint32_t color) {
  long suma = 0;

  for (int i = 0; i < 100; i++) {
    int led = primerLed + (i % 6);
    stripGames.setPixelColor(led, color);
    stripGames.show();
    beep(25);
    suma += analogRead(pin);
    delay(10);
    stripGames.setPixelColor(led, 0);
  }

  int umbral = suma / 100 + 250;
  if (umbral > 4090) umbral = 4060;     // sensor obstruido
  return umbral;
}

void calibracion() {
  delay(500);
  sensorA.umbral = calibrarSensor(LDR_A, 0, stripGames.Color(255, 255, 0));
  sensorB.umbral = calibrarSensor(LDR_B, 6, stripGames.Color(0, 255, 0));
  stripGames.clear();
  mostrarFaltas();

  sensorA.tapado = false;
  sensorB.tapado = false;
  ldrCalibrados = true;
}

/* ================= LECTURA DE LOS LDR ================= */
void leerSensor(SensorLDR &s) {
  bool tapadoAhora = analogRead(s.pin) > s.umbral;
  unsigned long ahora = millis();

  if (tapadoAhora && !s.tapado) {                 // empieza a taparse
    s.tapado = true;
    s.atendido = false;
    s.inicio = ahora;
    beep(50);
  }
  else if (tapadoAhora && !s.atendido && ahora - s.inicio >= RESTA_TIEMPO) {
    s.atendido = true;                            // anula una sola vez
    anularUltimoGol();
  }
  else if (!tapadoAhora && s.tapado) {            // se destapa
    s.tapado = false;
    if (!s.atendido && ahora - s.inicio >= SUMA_TIEMPO) marcarGol(s.equipo);
  }
}

/* ================= BOTON DE BRILLO ================= */
void leerBotonBrillo() {
  bool btnActual = digitalRead(BTN_BRIGHT);
  if (btnActual == LOW && btnEstadoAnterior == HIGH) {
    brilloIndex = (brilloIndex + 1) % 4;
    stripPuntos.setBrightness(nivelesBrillo[brilloIndex]);
    stripGames.setBrightness(nivelesBrillo[brilloIndex]);
    mostrarMarcador();
    mostrarFaltas();
    delay(200);
  }
  btnEstadoAnterior = btnActual;
}

/* ================= SETUP ================= */
void setup() {
  // Solo TX: el GPIO 3 (RX) queda libre para el buzzer
  Serial.begin(115200, SERIAL_8N1, -1, 1);

  pinMode(BUZZER_PIN, OUTPUT);
  pinMode(BTN_BRIGHT, INPUT_PULLUP);
  pinMode(MODE_BLU, INPUT_PULLUP);

  pinMode(BTN_FALTA_A, INPUT_PULLUP);
  pinMode(BTN_FALTA_B, INPUT_PULLUP);
  pinMode(BTN_CORREGIR, INPUT_PULLUP);

  stripPuntos.begin();
  stripGames.begin();
  stripPuntos.setBrightness(nivelesBrillo[0]);
  stripGames.setBrightness(nivelesBrillo[0]);
  stripGames.show();
  mostrarMarcador();

  colaComandos = xQueueCreate(10, sizeof(Comando));

  WiFi.mode(WIFI_STA);
  if (esp_now_init() == ESP_OK) {
    esp_now_register_recv_cb(OnDataRecv);
    Serial.println("Receptor listo");
  } else {
    Serial.println("Error iniciando ESP-NOW");
  }

  beep(200); delay(400);
  beep(200); delay(400);
  beep(200); delay(400);
}

/* ================= LOOP ================= */
void loop() {
  atenderControl();
  leerBotonBrillo();
  leerPulsadoresFaltas();
  actualizarParpadeo();

  if (digitalRead(MODE_BLU) == LOW) {
    // Puenteado: solo control remoto
    ldrCalibrados = false;
  } else {
    // Sin puente: calibra la primera vez (o al quitar el puente)
    if (!ldrCalibrados) calibracion();
    leerSensor(sensorA);
    leerSensor(sensorB);
  }

  delay(20);
}
