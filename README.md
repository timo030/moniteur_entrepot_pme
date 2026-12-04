# Moniteur IoT d'entrepôt pour PME

Prototype d'aide à la décision basé sur l'IoT. Il surveille la **température**, le **niveau de stock** et l'**éclairage** d'un entrepôt, pilote automatiquement un **ventilateur** (moteur) et envoie des **alertes** aux gestionnaires.

## 1. Contexte et objectifs

Une PME locale subit :

- des **ruptures de stock** fréquentes, faute de suivi en temps réel ;
- une **surconsommation électrique** (ventilateurs de climatisation, éclairage de sécurité laissé allumé).

Le prototype répond à ces problèmes en :

1. mesurant en continu les grandeurs physiques utiles ;
2. déclenchant automatiquement la ventilation selon la température ;
3. alertant les gestionnaires (surchauffe, rupture de stock imminente, éclairage allumé trop longtemps) ;
4. restant **autonome sans réseau** : la ventilation continue de fonctionner si le Wi-Fi tombe.

## 2. Architecture

```mermaid
flowchart LR
    A[Capteurs passifs<br/>NTC, FSR, LDR] --> B[Microcontrôleur<br/>ESP32 / Arduino]
    B --> C[Réseau<br/>Wi-Fi + MQTT]
    C --> D[Cloud<br/>Broker MQTT]
    D --> E[Application<br/>Tableau de bord]
    B --> F[Actionneurs<br/>Moteur + LED]
    E -. commande AUTO/ON/OFF .-> B
```

Le code suit quatre étapes, chacune correspondant à une fonction du sketch :

| Étape | Rôle | Fonctions |
|---|---|---|
| 1. Lecture | Acquérir les tensions des capteurs | `lireCapteurs()`, `lireADC()` |
| 2. Traitement | Convertir en °C et %, détecter les alertes | `traiter()`, `adcVersTempC()` |
| 3. Envoi | Publier mesures et alertes via MQTT | `envoyer()` |
| 4. Contrôle | Piloter le moteur et la LED | `controler()`, `majLED()` |

### Rôle du système d'exploitation (ESP32)

L'ESP32 embarque **FreeRTOS**, un système d'exploitation temps réel. Le sketch crée deux tâches :

| Tâche | Cœur | Priorité | Mission |
|---|---|---|---|
| `tacheLecture` | 1 | 2 | Lecture, traitement, contrôle (toutes les 2 s) |
| `tacheReseau` | 0 | 1 | Wi-Fi, MQTT, publication |

Une **file d'attente** (`fileMesures`) transfère les mesures de la première tâche vers la seconde. Elle découple l'acquisition du réseau : si le cloud est injoignable, la lecture et le contrôle local continuent. Sur Arduino Uno, il n'y a pas de système d'exploitation : tout tourne dans une boucle unique cadencée par `millis()`.

## 3. Matériel

| Composant | Rôle | Quantité |
|---|---|---|
| ESP32 DevKit (ou Arduino Uno) | Microcontrôleur | 1 |
| Thermistance NTC 10 kΩ (Beta 3950) | Température | 1 |
| Capteur de force FSR | Estimation du niveau de stock | 1 |
| Photorésistance LDR | Détection de l'éclairage | 1 |
| Résistances 10 kΩ | Diviseurs de tension | 3 |
| Moteur DC (ventilateur) + alimentation 5 V externe | Actionneur de ventilation | 1 |
| Transistor NPN 2N2222 | Commande du moteur | 1 |
| Diode 1N4007 | Protection contre les pics du moteur | 1 |
| Résistance 1 kΩ | Base du transistor | 1 |
| LED + résistance 220 Ω | Affichage d'état | 1 |
| Breadboard et fils | Câblage | |

## 4. Câblage

### Capteurs (entrées analogiques)

Chaque capteur est une résistance variable placée dans un diviseur de tension avec une résistance fixe de 10 kΩ.

| Capteur | Montage | Broche ESP32 | Broche Uno |
|---|---|---|---|
| NTC | 3V3 → R 10 kΩ → nœud → NTC → GND | GPIO34 | A0 |
| FSR | 3V3 → FSR → nœud → R 10 kΩ → GND | GPIO35 | A1 |
| LDR | 3V3 → LDR → nœud → R 10 kΩ → GND | GPIO32 | A2 |

Le **nœud** est le point central relié à la broche analogique. Sur Arduino Uno, remplacez 3V3 par 5V.

### Actionneurs (sorties)

| Sortie | Montage | Broche ESP32 | Broche Uno |
|---|---|---|---|
| Moteur | Broche → R 1 kΩ → base du 2N2222. Moteur entre +5 V externe et collecteur. Émetteur au GND. Diode 1N4007 en parallèle du moteur (cathode côté +5 V). | GPIO25 (PWM) | D9 (PWM) |
| LED d'état | Broche → R 220 Ω → LED → GND | GPIO26 | D13 |

### Règles de sécurité

- Ne branchez **jamais** le moteur directement sur une broche du microcontrôleur.
- Reliez le **GND de l'alimentation du moteur** à celui de l'ESP32.
- Les capteurs sont sur l'**ADC1** (GPIO32 à 39) : l'ADC2 est inutilisable quand le Wi-Fi est actif.
- Les entrées de l'ESP32 supportent **3,3 V maximum**.
- Si vous utilisez un ESP-01 avec un Arduino Uno, intercalez un diviseur de tension 1 kΩ / 2 kΩ sur la ligne RX de l'ESP-01 et alimentez-le avec un régulateur 3,3 V dédié.

## 5. Chaîne de mesure des capteurs

Chaque mesure suit la même chaîne : grandeur physique → variation de résistance → tension (diviseur) → valeur ADC → grandeur calculée.

| Grandeur | Capteur | Variation électrique | Conversion |
|---|---|---|---|
| Température | NTC | La résistance baisse quand la température monte | `R = R_fixe × adc / (ADC_MAX − adc)`, puis `1/T = 1/T₀ + ln(R/R₀)/B` |
| Stock | FSR | La résistance baisse quand la charge augmente | Interpolation linéaire entre étagère vide et pleine |
| Éclairage | LDR | La résistance baisse quand la lumière augmente | `adc / ADC_MAX × 100` (pourcentage relatif) |

Le bruit est atténué par **sur-échantillonnage** : 16 lectures sont moyennées à chaque mesure. Si la NTC est débranchée ou en court-circuit, le code déclare un **défaut capteur** et active le ventilateur par sécurité.

## 6. Logique de décision

| Situation | Action |
|---|---|
| Température ≥ 30 °C | Le ventilateur démarre |
| Température ≤ 28 °C | Le ventilateur s'arrête (hystérésis de 2 °C) |
| Entre 30 °C et 40 °C | Vitesse proportionnelle (PWM de 90 à 255) |
| Température ≥ 35 °C | Alerte `SURCHAUFFE` |
| Niveau de stock ≤ 20 % | Alerte `RUPTURE_STOCK` |
| Éclairage allumé plus longtemps que `DUREE_LUM_MS` | Alerte `ECLAIRAGE_PROLONGE` |
| Capteur de température déconnecté | Alerte `DEFAUT_CAPTEUR_TEMP`, ventilateur à 100 % |

### Signification de la LED

| État de la LED | Signification |
|---|---|
| Allumée fixe | Fonctionnement normal |
| Clignotement rapide (200 ms) | Au moins une alerte active |
| Clignotement lent (1 s) | Cloud injoignable |

## 7. Communication MQTT

Broker par défaut : `broker.hivemq.com:1883` (public, **uniquement pour les tests**).

| Topic | Sens | Contenu |
|---|---|---|
| `pme/entrepot1/mesures` | Publication | JSON des mesures (toutes les 10 s, ou dès qu'une alerte change) |
| `pme/entrepot1/alerte` | Publication | Texte listant les alertes actives |
| `pme/entrepot1/commande` | Abonnement | `AUTO`, `ON` ou `OFF` pour le ventilateur |

Exemple de message sur `mesures` :

```json
{"temp":31.4,"stock":18,"lum":72,"ventilo":38,"al_temp":0,"al_stock":1,"al_lum":0,"defaut":0}
```

| Champ | Signification |
|---|---|
| `temp` | Température en °C |
| `stock` | Niveau de stock estimé en % |
| `lum` | Luminosité relative en % |
| `ventilo` | Vitesse du ventilateur en % |
| `al_temp`, `al_stock`, `al_lum` | Alertes (1 = active) |
| `defaut` | Défaut du capteur de température (1 = défaut) |

## 8. Installation

### Prérequis

- [Arduino IDE 2.x](https://www.arduino.cc/en/software)
- Carte ESP32 : dans **Fichier → Préférences**, ajoutez l'URL du gestionnaire de cartes Espressif, puis installez **esp32 by Espressif Systems** via **Outils → Type de carte → Gestionnaire de cartes**.
- Bibliothèque **PubSubClient** (Nick O'Leary) via **Croquis → Inclure une bibliothèque → Gérer les bibliothèques**.

### Configuration

Dans le sketch, modifiez :

```cpp
const char* WIFI_SSID = "NOM_DU_WIFI";
const char* WIFI_PASS = "MOT_DE_PASSE";
```

> Ne publiez jamais vos vrais identifiants Wi-Fi sur GitHub.

### Téléversement

1. Branchez la carte en USB.
2. **Outils → Type de carte → ESP32 Dev Module** (ou Arduino Uno).
3. **Outils → Port** : choisissez le port de la carte.
4. Cliquez sur **Vérifier**, puis **Téléverser**. Sur ESP32, maintenez le bouton **BOOT** si « Connecting... » reste bloqué.
5. Ouvrez le **Moniteur série** à **115200 bauds**.

## 9. Calibration

Les valeurs suivantes sont à ajuster sur site, en haut du sketch :

| Paramètre | Rôle |
|---|---|
| `T_ON_C`, `T_OFF_C`, `T_MAX_C`, `T_ALERTE_C` | Seuils de température selon vos produits et le climat local |
| `ADC_STOCK_VIDE`, `ADC_STOCK_PLEIN` | Lecture du FSR avec l'étagère vide, puis pleine (visible dans le moniteur série) |
| `STOCK_ALERTE_PCT` | Niveau déclenchant l'alerte de rupture |
| `SEUIL_LUM_PCT`, `DUREE_LUM_MS` | Seuil de luminosité et durée d'éclairage tolérée (1 min pour la démo, 30 min en réel) |
| `BETA`, `R0` | Caractéristiques de votre NTC (voir sa fiche technique) |

## 10. Tests de validation

1. **Ventilation** : chauffez la NTC avec les doigts. Le moteur démarre vers 30 °C et sa vitesse augmente.
2. **Stock** : appuyez sur le FSR. Le niveau monte. À vide, l'alerte de rupture est active dès le démarrage, ce qui est normal sur table.
3. **Éclairage** : éclairez la LDR plus longtemps que `DUREE_LUM_MS`. L'alerte `ECLAIRAGE_PROLONGE` apparaît.
4. **Autonomie** : coupez le Wi-Fi. La LED clignote lentement, mais le ventilateur reste piloté localement.
5. **Commande à distance** : avec un client MQTT (MQTT Explorer, Node-RED), abonnez-vous à `pme/entrepot1/#` puis publiez `ON` sur `pme/entrepot1/commande`.

## 11. Limites et évolutions

- Le FSR donne une **estimation** du stock, pas une pesée précise. En production, une cellule de charge avec module HX711 serait plus fiable.
- Le broker public est à remplacer par un broker **Mosquitto** sécurisé (mot de passe, TLS) pour un usage réel.
- Si le réseau est coupé, les mesures non envoyées sont abandonnées. Une évolution possible : les stocker sur carte SD puis les renvoyer au retour du réseau.
- Pistes d'amélioration : tableau de bord Node-RED ou Grafana, notifications SMS ou e-mail, capteur de courant pour mesurer la consommation réelle, relais pour piloter un vrai éclairage.

## 12. Structure du dépôt

```
moniteur-entrepot-iot/
├── motor/
│   └── motor.ino        # code source (ESP32 / Arduino)
├── schema.png           # schéma de câblage
├── README.md            # cette documentation
└── LICENSE              # licence (MIT conseillée)
```

> Le fichier `.ino` doit rester dans un dossier portant le même nom que lui (ici `motor/motor.ino`), sinon l'Arduino IDE refuse de l'ouvrir.

## 13. Licence

Projet distribué sous licence MIT (voir `LICENSE`).
