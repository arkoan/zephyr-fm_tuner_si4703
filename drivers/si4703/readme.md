# Driver SI4703 — Tuner FM avec décodage RDS

Driver Zephyr pour le récepteur FM **Silicon Labs SI4703**.
Il gère l'initialisation du composant, l'accord en fréquence, le contrôle du volume
et le décodage des trames RDS (PS et RadioText).

---

## Fichiers

| Fichier          | Rôle                                                    |
|------------------|---------------------------------------------------------|
| `si4703.c`       | Implémentation complète du driver                       |
| `si4703.h`       | API publique et structures de données                   |
| `si4703_regs.h`  | Adresses et masques des registres internes du SI4703    |
| `CMakeLists.txt` | Intégration dans le système de build Zephyr             |
| `Kconfig`        | Options de configuration (activation, niveau de log)    |

---

## Dépendances

### Dépendances Kconfig

| Option Kconfig | Raison                                      |
|----------------|---------------------------------------------|
| `CONFIG_I2C`   | Communication avec le SI4703 (adresse 0x10) |
| `CONFIG_GPIO`  | Contrôle des signaux RESET, SEN, SDIO, INT  |

Ces dépendances sont déclarées dans le `Kconfig` du driver ; elles sont vérifiées
automatiquement à la configuration.

### Dépendances Device Tree

Le nœud Device Tree doit déclarer le compatible `"silabs,si4703"` avec les
propriétés suivantes :

| Propriété      | Type            | Obligatoire | Description                              |
|----------------|-----------------|-------------|------------------------------------------|
| `reg`          | int             | oui         | Adresse I2C (0x10)                       |
| `reset-gpios`  | phandle-array   | oui         | GPIO de reset (actif bas)                |
| `sen-gpios`    | phandle-array   | non         | GPIO SEN — sélection mode I2C vs 3-wire  |
| `sdio-gpios`   | phandle-array   | non         | GPIO SDIO — forcé bas au reset           |
| `int-gpios`    | phandle-array   | non         | GPIO d'interruption STC/RDS (actif bas)  |

---

## Intégration dans un projet

### 1. CMakeLists.txt

```cmake
# Déclarer le répertoire DTS bindings
list(APPEND DTS_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/drivers/si4703)

add_subdirectory(drivers/si4703)
target_include_directories(app PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/drivers/si4703)
```

### 2. Kconfig / prj.conf

```kconfig
CONFIG_I2C=y
CONFIG_GPIO=y
CONFIG_SI4703=y
```

Pour ajuster le niveau de log du driver :

```kconfig
CONFIG_SI4703_LOG_LEVEL_DBG=y   # DEBUG
CONFIG_SI4703_LOG_LEVEL_INF=y   # INFO (défaut)
```

### 3. Device Tree (app.overlay)

```dts
&pinctrl {
    i2c0_default: i2c0_default {
        group1 {
            pinmux = <I2C0_SDA_GPIO8>, <I2C0_SCL_GPIO9>;
            bias-pull-up;
        };
    };
};

&i2c0 {
    status = "okay";
    clock-frequency = <I2C_BITRATE_STANDARD>;
    pinctrl-0 = <&i2c0_default>;
    pinctrl-names = "default";

    si4703: radio@10 {
        compatible = "silabs,si4703";
        reg = <0x10>;

        reset-gpios  = <&gpio0 4  GPIO_ACTIVE_LOW>;
        sen-gpios    = <&gpio0 18 GPIO_ACTIVE_HIGH>;
        sdio-gpios   = <&gpio0 8  GPIO_ACTIVE_HIGH>;
        int-gpios    = <&gpio0 3  GPIO_ACTIVE_LOW>;

        status = "okay";
    };
};
```

---

## Séquence d'initialisation

Le driver effectue automatiquement cette séquence lors du `POST_KERNEL` :

1. Initialisation du mutex et des sémaphores internes.
2. Configuration des GPIO (SEN haut, SDIO bas open-drain).
3. Attente 100 ms.
4. Mise haut de RESET puis retombée à bas après 100 ms — libère le SI4703.
5. Relâchement de SDIO (entrée) pour laisser le bus I2C prendre la main.
6. Application du pinctrl I2C (`PINCTRL_STATE_DEFAULT`).
7. Configuration du bus I2C en mode standard (100 kHz).
8. Tentative de recovery bus I2C (`i2c_recover_bus`).
9. Configuration et activation de l'interruption GPIO sur INT (front descendant).

Après `si4703_init`, le composant est en mode veille oscillateur.
Il faut appeler `si4703_power_up` avant tout usage.

---

## API publique

Toutes les fonctions retournent `0` en cas de succès, un code errno négatif sinon.

### `si4703_power_up`

```c
int si4703_power_up(const struct device *dev);
```

Active l'oscillateur externe (XOSCEN), attend 500 ms, puis active le module
(`ENABLE`), désactive le mute (`DMUTE`) et active le décodeur RDS avec interruption.

### `si4703_set_frequency`

```c
int si4703_set_frequency(const struct device *dev, uint32_t freq_khz);
```

Accorde le tuner sur la fréquence `freq_khz` (en kHz, plage 87 500 – 108 000).
La bande Europe (87,5–108 MHz) et l'espacement 100 kHz sont appliqués.
Retourne `-EINVAL` si la fréquence est hors plage, `-EIO` si le bit STC
n'est pas levé dans les 120 ms.

### `si4703_set_volume`

```c
int si4703_set_volume(const struct device *dev, uint8_t volume);
```

Règle le volume de 0 (muet) à 15 (maximum). Retourne `-EINVAL` si > 15.

### `si4703_get_rssi`

```c
int si4703_get_rssi(const struct device *dev, uint8_t *rssi);
```

Lit le niveau de signal reçu (RSSI, 0–127 dBµV) depuis `STATUSRSSI[7:0]`.

### `si4703_enable_rds`

```c
int si4703_enable_rds(const struct device *dev);
```

Active le décodage RDS (bit RDS + interruption RDSIEN sur GPIO2).

### `si4703_wait_rds`

```c
int si4703_wait_rds(const struct device *dev, k_timeout_t timeout);
```

Bloque jusqu'à la prochaine interruption RDS/STC.
Utilise `K_FOREVER` pour attendre indéfiniment, `K_NO_WAIT` pour tester sans bloquer.

### `si4703_read_rds_group`

```c
int si4703_read_rds_group(const struct device *dev,
                          struct si4703_rds_group *group);
```

Lit une trame RDS brute (PI, groupe B, C, D) et met à jour en interne le PS et
le RadioText. Retourne `-EAGAIN` si aucune trame n'est disponible.

### `si4703_read_rds_text`

```c
int si4703_read_rds_text(const struct device *dev,
                         struct si4703_rds_text *text,
                         k_timeout_t timeout);
```

Attend qu'un nouveau texte PS ou RT soit complet et le copie dans `text`.
`text->ps` (9 octets) contient le nom de la station, `text->rt` (65 octets)
contient le RadioText.

### `si4703_read_device_id`

```c
int si4703_read_device_id(const struct device *dev, uint16_t *device_id);
```

Lit le registre `DEVICEID` (0x00). Permet de vérifier la présence du composant
sur le bus I2C.

### `si4703_scan_stations`

```c
int si4703_scan_stations(const struct device *dev,
                         struct si4703_station *stations,
                         uint8_t max_stations,
                         uint8_t *found_count);
```

Balaye la totalité de la bande FM (87,5–108 MHz) de bas en haut et remplit le
tableau `stations` avec les stations trouvées.

Pour chaque station, le driver :
1. Effectue un seek vers le haut (`SEEK=1 SEEKUP=1 SKMODE=1`) et attend `STC`.
2. Enregistre la fréquence (depuis `READCHAN`) et le RSSI.
3. Attend jusqu'à **5 s** le nom RDS complet (PS, 4 segments).
4. Enregistre le PS s'il arrive dans le délai, sinon laisse des espaces.

**Cette fonction est bloquante.** La durée totale dépend du nombre de stations
et de leur activité RDS (typiquement quelques minutes pour une bande complète).
À l'issue, le tuner reste accordé sur la dernière station détectée.

| Paramètre      | Sens    | Description                                                       |
|----------------|---------|-------------------------------------------------------------------|
| `stations`     | sortie  | Tableau à remplir (alloué par l'appelant)                         |
| `max_stations` | entrée  | Capacité du tableau                                               |
| `rssi_min`     | entrée  | Seuil RSSI minimal (0–127 dBµV) — stations en dessous ignorées   |
| `found_count`  | sortie  | Nombre de stations retenues après filtrage                        |

**Utilisation typique :**

```c
#define MAX_STATIONS 20
struct si4703_station stations[MAX_STATIONS];
uint8_t count;

si4703_scan_stations(radio, stations, MAX_STATIONS, 10, &count);

for (int i = 0; i < count; i++) {
    printk("%u kHz  RSSI=%u  PS=\"%s\"\n",
           stations[i].freq_khz,
           stations[i].rssi,
           stations[i].ps);
}
```

**Struct `si4703_station` :**

```c
struct si4703_station {
    uint32_t freq_khz; /* fréquence en kHz (ex: 92400 pour 92,4 MHz) */
    uint8_t  rssi;     /* niveau de signal reçu (0–127 dBµV)          */
    char     ps[9];    /* nom de station RDS (PS), null-terminé       */
};
```

---

### `si4703_dump_regs_verbose`

```c
int si4703_dump_regs_verbose(const struct device *dev);
```

Affiche sur la console les 16 registres internes (0x00–0x0F) via `printk`.
Utile pour le débogage.

---

## Exemple d'utilisation complet

```c
#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include "si4703.h"

#define SI4703_NODE DT_NODELABEL(si4703)
static const struct device *radio = DEVICE_DT_GET(SI4703_NODE);

int main(void)
{
    if (!device_is_ready(radio)) {
        return -ENODEV;
    }

    /* 1. Mise sous tension */
    si4703_power_up(radio);
    k_msleep(200);

    /* 2. Volume et fréquence */
    si4703_set_volume(radio, 8);
    si4703_set_frequency(radio, 92400);  /* 92,4 MHz */

    /* 3. Lecture RDS en boucle */
    while (1) {
        if (si4703_wait_rds(radio, K_FOREVER) == 0) {
            struct si4703_rds_group group;
            struct si4703_rds_text  text;

            si4703_read_rds_group(radio, &group);

            if (si4703_read_rds_text(radio, &text, K_NO_WAIT) == 0) {
                printk("PS=\"%s\"  RT=\"%s\"\n", text.ps, text.rt);
            }
        }
    }
}
```

---

## Notes importantes

- Le bus I2C doit être configuré à **100 kHz** (I2C_BITRATE_STANDARD). Le SI4703
  n'est pas compatible avec le mode fast (400 kHz) dans certaines configurations.
- Le signal **SDIO doit être maintenu bas au moment du reset** pour forcer le mode
  I2C (à la place du mode 3-wire SPI). Le driver le gère automatiquement.
- Le registre **TEST1 doit recevoir 0x8100** (XOSCEN) avant le power-up ; sans
  cela, l'oscillateur interne ne démarre pas.
- **SEEKTH** (SYSCONFIG2[15:8]) est fixé à `0x0C` dans `si4703_power_up`. La
  valeur par défaut du chip après reset est `0x00` (arrêt sur tout porteuse) ;
  `0x0C` est la valeur recommandée par l'AN232 pour ne stopper que sur des
  stations avec un SNR correct.
- Après avoir effacé le bit TUNE, attendre au moins **20 ms** avant de relire
  les registres pour laisser STC retomber.
