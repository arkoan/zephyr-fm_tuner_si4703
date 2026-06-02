/**
 * @file app_si4703.c
 * @brief Module applicatif SI4703 — implémentation.
 *
 * Ce module porte toute la logique applicative du tuner FM SI4703 :
 *  - Initialisation séquentielle du composant (power up, scan, accord).
 *  - Gestion du bouton BOOT pour le changement de station.
 *  - Thread de lecture périodique du RSSI.
 *  - Thread de changement de station sur interruption bouton.
 *  - Thread de décodage et d'affichage des trames RDS.
 *
 * Le driver bas-niveau (drivers/si4703/) reste intouché ; ce module ne fait
 * qu'utiliser son API publique (si4703.h).
 */

#include "app_si4703.h"
#include "si4703.h"

#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(si4703_app, LOG_LEVEL_INF);

/* ── Constantes de configuration ─────────────────────────────────────────── */

/** Nœud Device Tree du SI4703 (défini dans app.overlay). */
#define SI4703_NODE DT_NODELABEL(si4703)

/** Capacité maximale du tableau de stations FM en mémoire. */
#define MAX_STATIONS 40U

/** Volume initial (0 = muet, 15 = maximum). */
#define INITIAL_VOLUME 5U

/**
 * @brief Seuil RSSI minimal en dBµV pour retenir une station lors du scan.
 *
 * Les stations dont le RSSI est inférieur à ce seuil sont ignorées afin de
 * ne conserver que les émetteurs suffisamment puissants.
 */
#define SCAN_RSSI_MIN 10U

/* ── Ressources matérielles ──────────────────────────────────────────────── */

/** Device SI4703 résolu au compile-time depuis le Device Tree. */
static const struct device *const radio = DEVICE_DT_GET(SI4703_NODE);

/** Tableau des stations trouvées lors du scan initial. */
static struct si4703_station stations[MAX_STATIONS];

/** Nombre de stations retenues (rempli par si4703_scan_stations). */
static uint8_t station_count;

/** Index de la station courante dans stations[]. */
static uint8_t current_station_idx;

/* ── Bouton BOOT ─────────────────────────────────────────────────────────── */

/*
 * gpio0 est déjà référencé dans le DTS via les GPIOs du SI4703.
 * Le bouton BOOT du DevKitC ESP32-S3 est câblé sur GPIO0 pin 0, actif bas.
 */
static const struct device *const btn_gpio = DEVICE_DT_GET(DT_NODELABEL(gpio0));

/** Numéro de broche du bouton BOOT sur le DevKitC ESP32-S3. */
#define BOOT_BTN_PIN 0

static struct gpio_callback btn_cb_data;

/**
 * @brief Sémaphore signalé par l'ISR bouton BOOT.
 *
 * Valeur max = 1 : un seul changement en attente. Évite d'empiler des appuis
 * pendant la durée d'un accord (~140 ms) et garantit qu'un double-appui rapide
 * ne saute qu'une seule station.
 */
static K_SEM_DEFINE(btn_sem, 0, 1);

/* ── Barrière de démarrage ───────────────────────────────────────────────── */

/**
 * @brief Sémaphore de synchronisation posté après l'initialisation complète.
 *
 * Compte maximal = 3 (un jeton par thread : rssi_thread, station_thread,
 * rds_thread). Garantit qu'aucun thread n'accède au SI4703 avant que
 * start_si4703() ait terminé la séquence de démarrage.
 */
static K_SEM_DEFINE(radio_ready_sem, 0, 3);

/* ── Callback bouton BOOT ────────────────────────────────────────────────── */

/**
 * @brief ISR du bouton BOOT (front descendant, GPIO0 pin 0).
 *
 * @details
 * Applique un débounce logiciel de 50 ms pour filtrer les rebonds mécaniques.
 * Si l'appui est valide, signale btn_sem pour réveiller station_thread.
 *
 * L'ISR ne bloque jamais ; k_sem_give() est sûr depuis le contexte
 * d'interruption (non-bloquant par conception Zephyr).
 *
 * @param[in] dev   Device GPIO (non utilisé).
 * @param[in] cb    Structure de callback Zephyr (non utilisée).
 * @param[in] pins  Masque des pins déclencheurs (non utilisé).
 */
static void btn_pressed(const struct device *dev, struct gpio_callback *cb,
                        gpio_port_pins_t pins) {
  static int64_t last_press_ms;
  int64_t now = k_uptime_get();

  ARG_UNUSED(dev);
  ARG_UNUSED(cb);
  ARG_UNUSED(pins);

  if (now - last_press_ms > 50) {
    last_press_ms = now;
    k_sem_give(&btn_sem);
  }
}

/* ── Thread RSSI ─────────────────────────────────────────────────────────── */

/**
 * @brief Thread de lecture périodique du RSSI (toutes les secondes).
 *
 * @details
 * Attend radio_ready_sem pour ne démarrer qu'une fois le SI4703 opérationnel,
 * puis interroge si4703_get_rssi() chaque seconde et logue le résultat.
 *
 * Priorité K_PRIO_PREEMPT(10) — la plus basse des trois threads applicatifs.
 *
 * @param[in] a  Inutilisé (convention K_THREAD_DEFINE).
 * @param[in] b  Inutilisé.
 * @param[in] c  Inutilisé.
 */
static void rssi_thread_fn(void *a, void *b, void *c) {
  ARG_UNUSED(a);
  ARG_UNUSED(b);
  ARG_UNUSED(c);

  k_sem_take(&radio_ready_sem, K_FOREVER);
  LOG_INF("Thread RSSI démarré");

  while (1) {
    k_msleep(1000);

    uint8_t rssi;
    int ret = si4703_get_rssi(radio, &rssi);

    if (ret == 0) {
      LOG_INF("RSSI = %u dBuV", rssi);
    } else {
      LOG_ERR("Lecture RSSI échouée : %d", ret);
    }
  }
}

K_THREAD_DEFINE(rssi_tid, 2048, rssi_thread_fn, NULL, NULL, NULL,
                K_PRIO_PREEMPT(10), 0, 0);

/* ── Thread changement de station ────────────────────────────────────────── */

/**
 * @brief Thread de changement de station sur appui du bouton BOOT.
 *
 * @details
 * Attend radio_ready_sem, puis boucle indéfiniment sur btn_sem (signalé par
 * btn_pressed()). À chaque signal, incrémente current_station_idx modulo
 * station_count et accorde le SI4703 sur la fréquence correspondante.
 *
 * Priorité K_PRIO_PREEMPT(7) — entre rds_thread (8) et rssi_thread (10).
 *
 * @param[in] a  Inutilisé (convention K_THREAD_DEFINE).
 * @param[in] b  Inutilisé.
 * @param[in] c  Inutilisé.
 */
static void station_thread_fn(void *a, void *b, void *c) {
  ARG_UNUSED(a);
  ARG_UNUSED(b);
  ARG_UNUSED(c);

  k_sem_take(&radio_ready_sem, K_FOREVER);
  LOG_INF("Thread station démarré");

  while (1) {
    k_sem_take(&btn_sem, K_FOREVER);

    current_station_idx = (current_station_idx + 1) % station_count;

    int ret =
        si4703_set_frequency(radio, stations[current_station_idx].freq_khz);
    if (ret == 0) {
      LOG_INF("Station %u/%u : %u kHz  PS=\"%.8s\"", current_station_idx + 1,
              station_count, stations[current_station_idx].freq_khz,
              stations[current_station_idx].ps);
    } else {
      LOG_ERR("Changement de station échoué : %d", ret);
    }
  }
}

K_THREAD_DEFINE(station_tid, 2048, station_thread_fn, NULL, NULL, NULL,
                K_PRIO_PREEMPT(7), 0, 0);

/* ── Thread RDS ──────────────────────────────────────────────────────────── */

/**
 * @brief Thread de traitement continu des trames RDS.
 *
 * @details
 * Attend radio_ready_sem, puis bloque sur chaque interruption INT du SI4703
 * (signal STC ou nouvelle trame RDS). Lit le groupe RDS brut via
 * si4703_read_rds_group() et affiche PS + RT dès qu'ils sont disponibles.
 *
 * Priorité K_PRIO_PREEMPT(8) — entre station_thread (7) et rssi_thread (10).
 *
 * @param[in] a  Inutilisé (convention K_THREAD_DEFINE).
 * @param[in] b  Inutilisé.
 * @param[in] c  Inutilisé.
 */
static void rds_thread_fn(void *a, void *b, void *c) {
  ARG_UNUSED(a);
  ARG_UNUSED(b);
  ARG_UNUSED(c);

  k_sem_take(&radio_ready_sem, K_FOREVER);
  LOG_INF("Thread RDS démarré");

  while (1) {
    if (si4703_wait_rds(radio, K_FOREVER) != 0) {
      continue;
    }

    struct si4703_rds_group group;
    si4703_read_rds_group(radio, &group);

    struct si4703_rds_text text;
    if (si4703_read_rds_text(radio, &text, K_NO_WAIT) == 0) {
      LOG_INF("RDS: PS=\"%s\" RT=\"%s\"", text.ps, text.rt);
    }
  }
}

K_THREAD_DEFINE(rds_tid, 2048, rds_thread_fn, NULL, NULL, NULL,
                K_PRIO_PREEMPT(8), 0, 0);

/* ── Fonctions internes ──────────────────────────────────────────────────── */

/**
 * @brief Configure le bouton BOOT et active son interruption GPIO.
 *
 * Vérifie la disponibilité du device GPIO, configure la broche en entrée
 * avec pull-up, enregistre le callback et active l'interruption sur front
 * descendant. Toutes les erreurs sont loguées.
 *
 * @retval true   Bouton configuré avec succès.
 * @retval false  Device non prêt ou erreur de configuration GPIO.
 */
static bool setup_button(void) {
  int ret;

  if (!device_is_ready(btn_gpio)) {
    LOG_ERR("Device GPIO bouton non prêt");
    return false;
  }

  ret = gpio_pin_configure(btn_gpio, BOOT_BTN_PIN,
                           GPIO_INPUT | GPIO_ACTIVE_LOW | GPIO_PULL_UP);
  if (ret < 0) {
    LOG_ERR("gpio_pin_configure échoué : %d", ret);
    return false;
  }

  gpio_init_callback(&btn_cb_data, btn_pressed, BIT(BOOT_BTN_PIN));

  ret = gpio_add_callback(btn_gpio, &btn_cb_data);
  if (ret < 0) {
    LOG_ERR("gpio_add_callback échoué : %d", ret);
    return false;
  }

  ret = gpio_pin_interrupt_configure(btn_gpio, BOOT_BTN_PIN,
                                     GPIO_INT_EDGE_TO_ACTIVE);
  if (ret < 0) {
    LOG_ERR("gpio_pin_interrupt_configure échoué : %d", ret);
    return false;
  }

  LOG_INF("Bouton BOOT actif (GPIO0 pin %u)", BOOT_BTN_PIN);
  return true;
}

/* ── Point d'entrée du module ────────────────────────────────────────────── */

bool start_si4703(void) {
  uint16_t device_id;
  int ret;

  /* 1 — Vérification de présence du SI4703 sur le bus I2C. */
  if (!device_is_ready(radio)) {
    LOG_ERR("Device SI4703 non prêt");
    return false;
  }

  ret = si4703_read_device_id(radio, &device_id);
  if (ret < 0) {
    LOG_ERR("Lecture DEVICEID impossible : %d", ret);
    return false;
  }
  LOG_INF("SI4703 DEVICEID = 0x%04x", device_id);

  /* 2 — Mise sous tension : oscillateur, enable, RDS, SEEKTH. */
  ret = si4703_power_up(radio);
  if (ret < 0) {
    LOG_ERR("Power up échoué : %d", ret);
    return false;
  }
  LOG_INF("SI4703 sous tension");

  /* 3 — Volume initial. */
  ret = si4703_set_volume(radio, INITIAL_VOLUME);
  if (ret < 0) {
    LOG_ERR("Réglage du volume échoué : %d", ret);
    return false;
  }

  /* 4 — Scan complet de la bande FM (bloquant, peut durer plusieurs minutes).
   */
  LOG_INF("Démarrage du scan FM...");
  ret = si4703_scan_stations(radio, stations, MAX_STATIONS, SCAN_RSSI_MIN,
                             &station_count);
  if (ret < 0) {
    LOG_ERR("Scan FM échoué : %d", ret);
    return false;
  }
  LOG_INF("Scan terminé : %u station(s) trouvée(s)", station_count);

  if (station_count == 0) {
    LOG_WRN("Aucune station FM détectée — vérifier l'antenne");
    return false;
  }

  /* 5 — Accord sur la première station du scan. */
  current_station_idx = 0;
  ret = si4703_set_frequency(radio, stations[0].freq_khz);
  if (ret < 0) {
    LOG_ERR("Accord initial échoué : %d", ret);
    return false;
  }
  LOG_INF("Accordé sur %u kHz  PS=\"%.8s\"", stations[0].freq_khz,
          stations[0].ps);

  /*
   * 6 — Activation du bouton BOOT.
   * Délibérément placé après le scan pour éviter qu'un appui accidentel
   * pendant la phase d'initialisation ne signale btn_sem avant que
   * station_thread ne soit en état de le consommer.
   */
  if (!setup_button()) {
    return false;
  }

  /*
   * 7 — Épinglage des threads applicatifs sur CPU1 (APP_CPU).
   *
   * Les trois threads sont bloqués sur radio_ready_sem : on peut modifier
   * leur affinité CPU en toute sécurité avant de les débloquer.
   * CPU0 (PRO_CPU) est ainsi libéré pour le noyau et la séquence d'init.
   * Nécessite CONFIG_SMP=y, CONFIG_MP_NUM_CPUS=2, CONFIG_SCHED_CPU_MASK=y.
   */
  k_thread_cpu_mask_clear(rssi_tid);
  k_thread_cpu_mask_enable(rssi_tid, 1);

  k_thread_cpu_mask_clear(station_tid);
  k_thread_cpu_mask_enable(station_tid, 1);

  k_thread_cpu_mask_clear(rds_tid);
  k_thread_cpu_mask_enable(rds_tid, 1);

  /* 8 — Déblocage des threads (un jeton par thread). */
  k_sem_give(&radio_ready_sem); /* rssi_thread    */
  k_sem_give(&radio_ready_sem); /* station_thread */
  k_sem_give(&radio_ready_sem); /* rds_thread     */

  return true;
}
