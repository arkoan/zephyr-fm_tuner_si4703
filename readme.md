# radio_reveil — ESP32-S3 + SI4703

Application Zephyr pour la réception FM avec décodage RDS sur un ESP32-S3 DevKitC,
utilisant le tuner radio SI4703 de Silicon Labs via le bus I2C.

## Arborescence

```
esp32s3_si4703/
├── src/                   # Code applicatif (main)
├── drivers/si4703/        # Driver Zephyr pour le SI4703
├── tests_unitaires/       # Tests unitaires
├── app.overlay            # Configuration Device Tree de la carte
├── prj.conf               # Options Kconfig du projet
├── Kconfig                # Entrée Kconfig du projet
└── CMakeLists.txt         # Script de build
```

## Dépendances

| Composant          | Version minimale |
|--------------------|-----------------|
| Zephyr RTOS        | 3.x             |
| west               | 1.x             |
| ESP-IDF HAL        | fourni par west |
| Toolchain xtensa   | dans le PATH    |

## Câblage ESP32-S3 DevKitC ↔ SI4703

| Signal SI4703 | GPIO ESP32-S3 | Sens      | Notes                          |
|---------------|---------------|-----------|--------------------------------|
| SDA           | GPIO8         | Bidir     | I2C0 — résistance pull-up 4k7  |
| SCL           | GPIO9         | Sortie    | I2C0 — résistance pull-up 4k7  |
| RESET         | GPIO4         | Sortie    | Actif bas                      |
| SEN           | GPIO18        | Sortie    | Actif haut — sélection adresse I2C (0x10) |
| SDIO          | GPIO8         | Sortie    | Forcé bas au reset pour sélectionner le mode I2C |
| INT           | GPIO3         | Entrée    | Actif bas — interruption STC/RDS |

## Construction

```bash
west build -b esp32s3_devkitc/esp32s3/procpu
```

## Flashage

```bash
west flash
```

## Logs série

```bash
west espressif monitor
# ou
python -m serial.tools.miniterm <PORT> 115200
```

## Lancer les tests unitaires

Les tests unitaires se trouvent dans le répertoire `tests_unitaires/`.
Chaque sous-répertoire correspond à un module testé.

```bash
# Depuis la racine du projet
cd tests_unitaires
west build -b native_sim -t run
```

Voir le fichier [tests_unitaires/readme.md](tests_unitaires/readme.md) pour la liste
détaillée des tests et leurs résultats attendus.

## Fonctionnement de l'application

1. Initialisation du driver SI4703 (oscillateur, power-up)
2. Réglage du volume à 5/15
3. Accord sur 92.4 MHz
4. Lecture en boucle des trames RDS (PS + RadioText)
