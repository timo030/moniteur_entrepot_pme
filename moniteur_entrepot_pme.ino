/*
 * =====================================================================
 *  MONITEUR IoT D'ENTREPOT - PME
 *  Prototype d'aide a la decision : temperature, stock, eclairage
 * =====================================================================
 *  Architecture en 4 etapes :
 *    1) LECTURE     : lecture des capteurs passifs (entrees ADC)
 *    2) TRAITEMENT  : conversion en grandeurs physiques + alertes
 *    3) ENVOI       : publication MQTT (Wi-Fi) vers le cloud
 *    4) CONTROLE    : pilotage du moteur (ventilation) et de la LED
 *
 *  Cartes supportees :
 *    - ESP32 (recommande) : Wi-Fi + MQTT + FreeRTOS (2 taches)
 *    - Arduino Uno        : mode local, JSON envoye sur le port serie
 *
 *  Bibliotheque a installer (ESP32) : "PubSubClient" (Nick O'Leary)
 *  Moniteur serie : 115200 bauds
 * =====================================================================
 */

#include <Arduino.h>
#include <math.h>

// ---------------------------------------------------------------------
// 0. CHOIX DE LA PLATEFORME ET BROCHAGE
// ---------------------------------------------------------------------
#if defined(ESP32)
  #include <WiFi.h>
  #include <PubSubClient.h>
  #define PLATEFORME_ESP32 1
  #define ADC_MAX 4095.0f              // ADC 12 bits
  // Capteurs sur ADC1 (GPIO32-39) : l'ADC2 est inutilisable avec le Wi-Fi
  const uint8_t PIN_NTC    = 34;       // thermistance
  const uint8_t PIN_FSR    = 35;       // capteur de force (stock)
  const uint8_t PIN_LDR    = 32;       // photoresistance (eclairage)
  const uint8_t PIN_MOTEUR = 25;       // base du transistor (PWM)
  const uint8_t PIN_LED    = 26;       // LED d'etat
#else
  #define PLATEFORME_ESP32 0
  #define ADC_MAX 1023.0f              // ADC 10 bits
  const uint8_t PIN_NTC    = A0;
  const uint8_t PIN_FSR    = A1;
  const uint8_t PIN_LDR    = A2;
  const uint8_t PIN_MOTEUR = 9;        // broche PWM de l'Uno
  const uint8_t PIN_LED    = 13;
#endif

// ---------------------------------------------------------------------
// 1. PARAMETRES A ADAPTER A LA PME
// ---------------------------------------------------------------------
// --- Thermistance NTC (montage : Vref - R_FIXE - noeud - NTC - GND) ---
const float R_FIXE = 10000.0f;         // resistance fixe du diviseur (ohms)
const float R0     = 10000.0f;         // resistance NTC a 25 C (ohms)
const float T0_K   = 298.15f;          // 25 C en kelvins
const float BETA   = 3950.0f;          // coefficient Beta de la NTC

// --- Seuils de temperature (C) ---
const float T_ON_C     = 30.0f;        // le ventilateur demarre
const float T_OFF_C    = 28.0f;        // le ventilateur s'arrete (hysteresis)
const float T_MAX_C    = 40.0f;        // vitesse maximale atteinte a cette temperature
const float T_ALERTE_C = 35.0f;        // alerte surchauffe
const uint8_t PWM_MIN  = 90;           // vitesse minimale (0-255) pour faire tourner le moteur

// --- Stock (capteur FSR sous l'etagere), a calibrer sur site ---
const float ADC_STOCK_VIDE  = 0.05f * ADC_MAX;   // lecture etagere vide
const float ADC_STOCK_PLEIN = 0.80f * ADC_MAX;   // lecture etagere pleine
const float STOCK_ALERTE_PCT = 20.0f;            // alerte rupture imminente

// --- Eclairage (LDR) ---
const float SEUIL_LUM_PCT = 60.0f;               // au-dessus : lumiere consideree allumee
const uint32_t DUREE_LUM_MS = 60000UL;           // 1 min pour la demo (ex. 30 min en reel)

// --- Cadences ---
const uint32_t PERIODE_LECTURE_MS = 2000;        // lecture + controle
const uint32_t PERIODE_ENVOI_MS   = 10000;       // envoi periodique au cloud
const uint8_t  N_ECHANTILLONS     = 16;          // sur-echantillonnage (filtre du bruit)

#if PLATEFORME_ESP32

const char* WIFI_SSID = "TIMOTHEE";
const char* WIFI_PASS = "Gladiateur";
const char* MQTT_HOST = "broker.hivemq.com";     // broker public : TESTS UNIQUEMENT
const uint16_t MQTT_PORT = 1883;
const char* MQTT_CLIENT_ID = "pme-entrepot1-esp32";
const char* TOPIC_MESURES  = "pme/entrepot1/mesures";    // publication
const char* TOPIC_ALERTE   = "pme/entrepot1/alerte";     // publication
const char* TOPIC_COMMANDE = "pme/entrepot1/commande";   // abonnement : AUTO / ON / OFF
#endif

// 2. STRUCTURES ET VARIABLES PARTAGEES

struct Mesures {
  float adcNtc, adcFsr, adcLdr;        // valeurs brutes (grandeur electrique)
  float tempC;                         // temperature (C)
  float stockPct;                      // niveau de stock estime (%)
  float lumPct;                        // luminosite relative (%)
  bool  defautTemp;                    // capteur de temperature deconnecte/court-circuite
  bool  alTemp, alStock, alLum;        // alertes
  uint8_t pwm;                         // commande moteur appliquee (0-255)
};

enum ModeVentilo : uint8_t { MODE_AUTO = 0, MODE_ON, MODE_OFF };

volatile uint8_t modeVentilo  = MODE_AUTO;  // modifiable a distance par MQTT
volatile bool    alerteGlobale = false;     // lu par la LED
volatile bool    reseauOK      = true;      // vrai si le cloud est joignable


// 3. ACTIONNEURS : MOTEUR (PWM) ET LED

void moteurInit() {
#if PLATEFORME_ESP32
  #if defined(ESP_ARDUINO_VERSION_MAJOR) && ESP_ARDUINO_VERSION_MAJOR >= 3
    ledcAttach(PIN_MOTEUR, 5000, 8);          // core ESP32 v3.x : broche, 5 kHz, 8 bits
  #else
    ledcSetup(0, 5000, 8);                    // core ESP32 v2.x : canal 0
    ledcAttachPin(PIN_MOTEUR, 0);
  #endif
#else
  pinMode(PIN_MOTEUR, OUTPUT);
#endif
}

void moteurPWM(uint8_t duty) {
#if PLATEFORME_ESP32
  #if defined(ESP_ARDUINO_VERSION_MAJOR) && ESP_ARDUINO_VERSION_MAJOR >= 3
    ledcWrite(PIN_MOTEUR, duty);
  #else
    ledcWrite(0, duty);
  #endif
#else
  analogWrite(PIN_MOTEUR, duty);
#endif
}

// LED non bloquante : fixe = tout va bien, rapide = alerte, lent = cloud injoignable
void majLED() {
  static uint32_t t = 0;
  static bool etat = false;
  uint16_t periode = 0;
  if (alerteGlobale)  periode = 200;
  else if (!reseauOK) periode = 1000;

  if (periode == 0) { digitalWrite(PIN_LED, HIGH); return; }
  if (millis() - t >= periode) {
    t = millis();
    etat = !etat;
    digitalWrite(PIN_LED, etat);
  }
}


// 4. ETAPE 1 - LECTURE DES CAPTEURS

// Chaine de mesure : grandeur physique -> variation de resistance
//                    -> tension (diviseur) -> valeur ADC
float lireADC(uint8_t pin) {
  uint32_t somme = 0;
  for (uint8_t i = 0; i < N_ECHANTILLONS; i++) {
    somme += analogRead(pin);
    delayMicroseconds(200);
  }
  return (float)somme / N_ECHANTILLONS;
}

void lireCapteurs(Mesures &m) {
  m.adcNtc = lireADC(PIN_NTC);
  m.adcFsr = lireADC(PIN_FSR);
  m.adcLdr = lireADC(PIN_LDR);
}

// 5. ETAPE 2 - TRAITEMENT (conversion + detection des alertes)

// ADC -> resistance de la NTC -> temperature (equation du Beta)
float adcVersTempC(float adc) {
  if (adc <= 2.0f || adc >= ADC_MAX - 2.0f) return NAN;   // capteur ouvert ou en court-circuit
  float rNtc = R_FIXE * adc / (ADC_MAX - adc);            // diviseur de tension
  float invT = 1.0f / T0_K + log(rNtc / R0) / BETA;       // 1/T = 1/T0 + ln(R/R0)/B
  return 1.0f / invT - 273.15f;
}

void traiter(Mesures &m) {
  // Temperature
  float t = adcVersTempC(m.adcNtc);
  m.defautTemp = isnan(t);
  m.tempC = m.defautTemp ? 0.0f : t;

  // Stock : interpolation lineaire entre etagere vide et pleine (approximation)
  m.stockPct = (m.adcFsr - ADC_STOCK_VIDE) / (ADC_STOCK_PLEIN - ADC_STOCK_VIDE) * 100.0f;
  m.stockPct = constrain(m.stockPct, 0.0f, 100.0f);

  // Luminosite relative
  m.lumPct = m.adcLdr / ADC_MAX * 100.0f;

  // Alertes
  m.alTemp  = (!m.defautTemp) && (m.tempC >= T_ALERTE_C);
  m.alStock = (m.stockPct <= STOCK_ALERTE_PCT);

  // Eclairage allume trop longtemps : on chronometre la duree
  static uint32_t debutLum = 0;
  if (m.lumPct >= SEUIL_LUM_PCT) {
    if (debutLum == 0) debutLum = millis();
    m.alLum = (millis() - debutLum) >= DUREE_LUM_MS;
  } else {
    debutLum = 0;
    m.alLum = false;
  }
}


// 6. ETAPE 4 - CONTROLE DES ACTIONNEURS

void controler(Mesures &m) {
  static bool actif = false;            // etat memorise pour l'hysteresis

  if (modeVentilo == MODE_ON)       actif = true;
  else if (modeVentilo == MODE_OFF) actif = false;
  else {                                // mode AUTO
    if (m.defautTemp)               actif = true;    // securite : capteur HS => on ventile
    else if (m.tempC >= T_ON_C)     actif = true;
    else if (m.tempC <= T_OFF_C)    actif = false;
  }

  uint8_t pwm = 0;
  if (actif) {
    if (modeVentilo == MODE_ON || m.defautTemp) {
      pwm = 255;
    } else {                            // vitesse proportionnelle a la temperature
      float k = (m.tempC - T_ON_C) / (T_MAX_C - T_ON_C);
      k = constrain(k, 0.0f, 1.0f);
      pwm = (uint8_t)(PWM_MIN + k * (255 - PWM_MIN));
    }
  }
  moteurPWM(pwm);
  m.pwm = pwm;
}

// Enchaine lecture -> traitement -> controle
void cycleLecture(Mesures &m) {
  lireCapteurs(m);
  traiter(m);
  controler(m);
  alerteGlobale = m.alTemp || m.alStock || m.alLum || m.defautTemp;
}

// 7. FORMATAGE JSON (sans bibliotheque, compatible Uno et ESP32)

void formaterJSON(const Mesures &m, char *buf, size_t n) {
  int t10 = (int)lroundf(m.tempC * 10.0f);
  snprintf(buf, n,
    "{\"temp\":%s%d.%d,\"stock\":%d,\"lum\":%d,\"ventilo\":%d,"
    "\"al_temp\":%d,\"al_stock\":%d,\"al_lum\":%d,\"defaut\":%d}",
    (t10 < 0) ? "-" : "", abs(t10) / 10, abs(t10) % 10,
    (int)lroundf(m.stockPct), (int)lroundf(m.lumPct),
    (int)(((int)m.pwm * 100) / 255),
    (int)m.alTemp, (int)m.alStock, (int)m.alLum, (int)m.defautTemp);
}

uint8_t masqueAlertes(const Mesures &m) {
  return (m.alTemp ? 1 : 0) | (m.alStock ? 2 : 0) | (m.alLum ? 4 : 0) | (m.defautTemp ? 8 : 0);
}


//  PARTIE ESP32 : Wi-Fi + MQTT + deux taches FreeRTOS

#if PLATEFORME_ESP32

WiFiClient   clientWifi;
PubSubClient mqtt(clientWifi);
QueueHandle_t fileMesures;             // transfert tache lecture -> tache reseau

// Commande recue du cloud : "AUTO", "ON" ou "OFF"
void rappelMqtt(char *topic, byte *payload, unsigned int len) {
  String s;
  for (unsigned int i = 0; i < len; i++) s += (char)payload[i];
  s.trim();
  s.toUpperCase();
  if (s == "ON")        modeVentilo = MODE_ON;
  else if (s == "OFF")  modeVentilo = MODE_OFF;
  else if (s == "AUTO") modeVentilo = MODE_AUTO;
  Serial.printf("[MQTT] commande recue : %s\n", s.c_str());
}

// Verifie Wi-Fi et MQTT, reconnecte si besoin
void assurerConnexion() {
  if (WiFi.status() != WL_CONNECTED) {
    reseauOK = false;
    uint32_t t0 = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - t0 < 10000) {
      vTaskDelay(pdMS_TO_TICKS(250));
    }
    if (WiFi.status() != WL_CONNECTED) return;
  }
  if (!mqtt.connected()) {
    if (mqtt.connect(MQTT_CLIENT_ID)) mqtt.subscribe(TOPIC_COMMANDE);
  }
  reseauOK = mqtt.connected();
}

// ETAPE 3 - ENVOI
void envoyer(const Mesures &m) {
  char json[200];
  formaterJSON(m, json, sizeof(json));
  mqtt.publish(TOPIC_MESURES, json);

  char alerte[96];
  alerte[0] = '\0';
  if (m.alTemp)      strcat(alerte, "SURCHAUFFE ");
  if (m.alStock)     strcat(alerte, "RUPTURE_STOCK ");
  if (m.alLum)       strcat(alerte, "ECLAIRAGE_PROLONGE ");
  if (m.defautTemp)  strcat(alerte, "DEFAUT_CAPTEUR_TEMP ");
  if (alerte[0] != '\0') mqtt.publish(TOPIC_ALERTE, alerte);
}

// TACHE 1 (coeur 1) : lecture, traitement, controle. Fonctionne meme sans reseau.
void tacheLecture(void *param) {
  Mesures m;
  uint8_t alertesPrec = 0xFF;          // force un premier envoi
  uint32_t dernierEnvoi = 0;
  char json[200];

  for (;;) {
    cycleLecture(m);

    formaterJSON(m, json, sizeof(json));
    Serial.println(json);              // trace locale pour le moniteur serie

    // On envoie periodiquement, ou immediatement si une alerte change
    uint8_t al = masqueAlertes(m);
    if (al != alertesPrec || millis() - dernierEnvoi >= PERIODE_ENVOI_MS) {
      xQueueSend(fileMesures, &m, 0);  // non bloquant : le controle local reste prioritaire
      dernierEnvoi = millis();
      alertesPrec = al;
    }
    vTaskDelay(pdMS_TO_TICKS(PERIODE_LECTURE_MS));
  }
}

// TACHE 2 (coeur 0) : gestion du reseau et publication
void tacheReseau(void *param) {
  Mesures m;
  for (;;) {
    assurerConnexion();
    mqtt.loop();                       // traite les commandes entrantes
    if (xQueueReceive(fileMesures, &m, pdMS_TO_TICKS(200)) == pdTRUE) {
      if (reseauOK) envoyer(m);        // si le cloud est injoignable, la mesure est abandonnee
    }
  }
}

void setup() {
  Serial.begin(115200);
  pinMode(PIN_LED, OUTPUT);
  moteurInit();
  moteurPWM(0);

  analogReadResolution(12);
  analogSetAttenuation(ADC_11db);      // plage d'entree ~0 - 3,3 V

  reseauOK = false;
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  mqtt.setServer(MQTT_HOST, MQTT_PORT);
  mqtt.setCallback(rappelMqtt);

  fileMesures = xQueueCreate(4, sizeof(Mesures));
  xTaskCreatePinnedToCore(tacheLecture, "lecture", 5120, NULL, 2, NULL, 1);
  xTaskCreatePinnedToCore(tacheReseau,  "reseau",  6144, NULL, 1, NULL, 0);
}

// loop() est lui-meme une tache FreeRTOS : on s'en sert pour la LED
void loop() {
  majLED();
  vTaskDelay(pdMS_TO_TICKS(20));
}


//  PARTIE ARDUINO UNO : boucle unique, envoi sur le port serie

#else

void setup() {
  Serial.begin(115200);
  pinMode(PIN_LED, OUTPUT);
  moteurInit();
  moteurPWM(0);
}

void loop() {
  static Mesures m;
  static uint32_t tLecture = 0, tEnvoi = 0;
  char json[200];
  uint32_t maintenant = millis();

  if (maintenant - tLecture >= PERIODE_LECTURE_MS) {
    tLecture = maintenant;
    cycleLecture(m);
  }
  if (maintenant - tEnvoi >= PERIODE_ENVOI_MS) {
    tEnvoi = maintenant;
    formaterJSON(m, json, sizeof(json));
    Serial.println(json);              // a relayer vers une passerelle (PC, ESP-01...)
  }
  majLED();
}

#endif
