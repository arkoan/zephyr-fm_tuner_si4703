#ifndef SI4703_H
#define SI4703_H

#include <stdbool.h>
#include <stdint.h>
#include <zephyr/device.h>
#include <zephyr/kernel.h>

/* ── Constantes de configuration SYSCONFIG2 ─────────────────────────────── */

/** Bande FM Europe : 87,5–108 MHz (valeur du champ BAND de SYSCONFIG2). */
#define SI4703_SYSCONFIG2_BAND_EUROPE  (0x0 << 6)

/** Espacement de canal 100 kHz (valeur du champ SPACE de SYSCONFIG2). */
#define SI4703_SYSCONFIG2_SPACE_100KHZ (0x1 << 4)

/** Masque du champ BAND (bits 7:6 de SYSCONFIG2). */
#define SI4703_SYSCONFIG2_BAND_MASK    (0x3 << 6)

/** Masque du champ SPACE (bits 5:4 de SYSCONFIG2). */
#define SI4703_SYSCONFIG2_SPACE_MASK   (0x3 << 4)

/**
 * @brief Masque le champ VOLUME (4 bits bas de SYSCONFIG2).
 * @param x Valeur de volume (0–15).
 */
#define SI4703_VOLUME(x) ((x) & 0x0F)

/* ── Structures de données publiques ────────────────────────────────────── */

/**
 * @brief Résultat d'une station FM détectée lors d'un scan.
 *
 * Rempli par si4703_scan_stations() pour chaque station dont le RSSI
 * dépasse le seuil demandé.
 */
struct si4703_station {
  uint32_t freq_khz; /**< Fréquence en kHz (ex : 92400 pour 92,4 MHz).    */
  uint8_t  rssi;     /**< Niveau de signal reçu en dBµV (plage 0–127).    */
  char     ps[9];    /**< Nom de station RDS (Programme Service, 8 car. + \\0). */
};

/**
 * @brief Trame RDS brute lue depuis les registres RDSA–RDSD du SI4703.
 *
 * Contient les quatre mots de 16 bits d'un groupe RDS avant décodage.
 * À interpréter selon la norme RDS (EN 50067 / IEC 62106).
 */
struct si4703_rds_group {
  uint16_t pi; /**< Bloc A : Program Identification (identifiant de station).   */
  uint16_t b;  /**< Bloc B : type de groupe, version, numéro de segment, etc.   */
  uint16_t c;  /**< Bloc C : données dépendantes du type de groupe.             */
  uint16_t d;  /**< Bloc D : données dépendantes du type de groupe.             */
};

/**
 * @brief Texte RDS décodé : nom de station (PS) et RadioText (RT).
 *
 * Obtenu via si4703_read_rds_text() après que le driver a assemblé
 * plusieurs trames RDS consécutives.
 */
struct si4703_rds_text {
  char ps[9];  /**< Nom de station (Programme Service), 8 caractères + \\0.     */
  char rt[65]; /**< Texte libre RadioText, jusqu'à 64 caractères + \\0.        */
};

/* ── API publique ────────────────────────────────────────────────────────── */

/**
 * @brief Affiche dans le log les 16 registres internes du SI4703.
 *
 * Lit les registres 0x00–0x0F via I2C et les affiche avec LOG_INF.
 * Destiné au débogage matériel.
 *
 * @param[in] dev  Pointeur sur le device SI4703 (non NULL).
 *
 * @retval 0       Succès.
 * @retval <0      Erreur I2C (errno négatif).
 */
int si4703_dump_regs_verbose(const struct device *dev);

/**
 * @brief Lit le registre DEVICEID (0x00) du SI4703.
 *
 * Permet de vérifier la présence et l'identité du composant sur le bus I2C
 * avant toute autre initialisation. La valeur attendue est 0x1242.
 *
 * @param[in]  dev        Pointeur sur le device SI4703 (non NULL).
 * @param[out] device_id  Valeur du registre DEVICEID (uint16_t).
 *
 * @retval 0        Succès, *device_id est valide.
 * @retval -EINVAL  device_id est NULL.
 * @retval <0       Erreur I2C (errno négatif).
 */
int si4703_read_device_id(const struct device *dev, uint16_t *device_id);

/**
 * @brief Met le SI4703 sous tension et le configure pour la réception FM avec RDS.
 *
 * Séquence :
 *  1. Activation de l'oscillateur externe (XOSCEN dans TEST1), attente 500 ms.
 *  2. Activation du module (ENABLE), désactivation du mute (DMUTE).
 *  3. Activation RDS + interruption INT sur STC/RDS (GPIO2).
 *  4. Réglage du seuil de seek SEEKTH = 0x0C (recommandé par AN232).
 *
 * @param[in] dev  Pointeur sur le device SI4703 (non NULL).
 *
 * @retval 0   Succès, le SI4703 est prêt à recevoir.
 * @retval <0  Erreur I2C (errno négatif).
 */
int si4703_power_up(const struct device *dev);

/**
 * @brief Accorde le tuner sur une fréquence FM.
 *
 * Configure la bande Europe (87,5–108 MHz) et l'espacement 100 kHz,
 * lance l'accord matériel (bit TUNE) et attend la confirmation STC.
 * Le mutex interne est tenu pendant les 120 ms d'accord pour maintenir
 * le bus I2C silencieux — des lectures concurrentes corrompent le SI4703.
 * Le bit TUNE est toujours effacé en sortie, même en cas d'erreur.
 *
 * @param[in] dev       Pointeur sur le device SI4703 (non NULL).
 * @param[in] freq_khz  Fréquence cible en kHz (uint32_t, plage 87 500–108 000).
 *
 * @retval 0        Succès, tuner accordé sur freq_khz.
 * @retval -EINVAL  freq_khz est hors de la plage 87 500–108 000 kHz.
 * @retval -EIO     STC non levé après 120 ms (accord matériel échoué).
 * @retval <0       Erreur I2C (errno négatif).
 */
int si4703_set_frequency(const struct device *dev, uint32_t freq_khz);

/**
 * @brief Règle le volume de sortie audio du SI4703.
 *
 * @param[in] dev     Pointeur sur le device SI4703 (non NULL).
 * @param[in] volume  Niveau de volume (uint8_t, 0 = muet, 15 = maximum).
 *
 * @retval 0        Succès.
 * @retval -EINVAL  volume > 15.
 * @retval <0       Erreur I2C (errno négatif).
 */
int si4703_set_volume(const struct device *dev, uint8_t volume);

/**
 * @brief Lit le niveau de signal reçu (RSSI) de la station accordée.
 *
 * Lit les bits 7:0 du registre STATUSRSSI. La valeur est exprimée en dBµV.
 *
 * @param[in]  dev   Pointeur sur le device SI4703 (non NULL).
 * @param[out] rssi  Niveau RSSI lu (uint8_t *, plage 0–127 dBµV).
 *
 * @retval 0        Succès, *rssi est valide.
 * @retval -EINVAL  rssi est NULL.
 * @retval <0       Erreur I2C (errno négatif).
 */
int si4703_get_rssi(const struct device *dev, uint8_t *rssi);

/**
 * @brief Lit les indicateurs d'état de la réception courante.
 *
 * Lit le registre STATUSRSSI et en extrait trois indicateurs booléens.
 *
 * @param[in]  dev       Pointeur sur le device SI4703 (non NULL).
 * @param[out] stereo    bool* — vrai si la station est décodée en stéréo.
 * @param[out] afc_rail  bool* — vrai si l'AFC est en butée (signal faible
 *                       ou fréquence décalée).
 * @param[out] rds_sync  bool* — vrai si le décodeur RDS est synchronisé
 *                       sur le flux de données.
 *
 * @retval 0        Succès, les trois pointeurs sont valides.
 * @retval -EINVAL  Au moins un pointeur est NULL.
 * @retval <0       Erreur I2C (errno négatif).
 */
int si4703_get_reception_status(const struct device *dev, bool *stereo,
                                bool *afc_rail, bool *rds_sync);

/**
 * @brief Active le décodeur RDS et l'interruption associée sur GPIO2.
 *
 * Normalement inutile : si4703_power_up() active déjà le RDS.
 * Cette fonction permet de réactiver le RDS après une désactivation explicite.
 *
 * @param[in] dev  Pointeur sur le device SI4703 (non NULL).
 *
 * @retval 0   Succès.
 * @retval <0  Erreur I2C (errno négatif).
 */
int si4703_enable_rds(const struct device *dev);

/**
 * @brief Attend une interruption INT du SI4703 (STC ou nouveau groupe RDS).
 *
 * Bloque jusqu'à ce que la broche INT passe à l'état bas, signalant soit
 * la fin d'un accord/seek (STC=1), soit une nouvelle trame RDS disponible
 * (RDSR=1). À utiliser dans une boucle avec si4703_read_rds_group().
 *
 * @param[in] dev      Pointeur sur le device SI4703 (non NULL).
 * @param[in] timeout  Timeout Zephyr (k_timeout_t) : K_FOREVER pour attendre
 *                     indéfiniment, K_NO_WAIT pour tester sans bloquer,
 *                     K_MSEC(n) pour un délai en millisecondes.
 *
 * @retval 0       Une interruption est arrivée dans le délai imparti.
 * @retval -EAGAIN timeout = K_NO_WAIT et aucune interruption en attente.
 * @retval -EBUSY  timeout > 0 et délai expiré sans interruption.
 */
int si4703_wait_rds(const struct device *dev, k_timeout_t timeout);

/**
 * @brief Lit la prochaine trame RDS disponible et met à jour l'état interne.
 *
 * Effectue une lecture I2C des registres RDSA–RDSD et traite le groupe reçu :
 *  - Groupe type 0 (PS)  : accumule les segments du nom de station.
 *  - Groupe type 2 (RT)  : accumule les segments du RadioText.
 * Le sémaphore interne rds_frame_sem est signalé dès que PS ou RT est complet.
 *
 * @param[in]  dev    Pointeur sur le device SI4703 (non NULL).
 * @param[out] group  struct si4703_rds_group* — trame RDS brute lue (PI, B, C, D).
 *
 * @retval 0        Succès, *group contient la trame.
 * @retval -EINVAL  group est NULL.
 * @retval -EAGAIN  Le bit RDSR n'est pas levé (pas de nouvelle trame disponible).
 * @retval <0       Erreur I2C (errno négatif).
 */
int si4703_read_rds_group(const struct device *dev,
                          struct si4703_rds_group *group);

/**
 * @brief Attend et retourne le prochain texte RDS complet (PS + RT).
 *
 * Bloque jusqu'à ce qu'un PS ou RT complet soit disponible (ou que le timeout
 * expire), puis copie les chaînes assemblées dans *text. Un texte n'est signalé
 * que s'il diffère du précédent pour éviter les doublons.
 *
 * @param[in]  dev      Pointeur sur le device SI4703 (non NULL).
 * @param[out] text     struct si4703_rds_text* — destination du PS et du RT.
 * @param[in]  timeout  Timeout Zephyr (k_timeout_t) : K_FOREVER, K_NO_WAIT
 *                      ou K_MSEC(n).
 *
 * @retval 0        Succès, text->ps et text->rt sont remplis.
 * @retval -EINVAL  text est NULL.
 * @retval -EAGAIN  timeout = K_NO_WAIT et aucun texte complet en attente.
 * @retval -EBUSY   timeout > 0 et délai expiré.
 */
int si4703_read_rds_text(const struct device *dev, struct si4703_rds_text *text,
                         k_timeout_t timeout);

/**
 * @brief Effectue un balayage complet de la bande FM (87,5–108 MHz).
 *
 * Depuis le bas de la bande, enchaîne des seeks vers le haut jusqu'en limite
 * de bande ou jusqu'à atteindre max_stations. Pour chaque station dont le
 * RSSI >= rssi_min, attend jusqu'à 5 s le nom RDS (PS) ; les stations sous
 * le seuil sont ignorées sans attendre le PS, économisant du temps de scan.
 * Fonction bloquante. À l'issue, le tuner est accordé sur la dernière station
 * retenue.
 *
 * @param[in]  dev           Pointeur sur le device SI4703 (non NULL).
 * @param[out] stations      struct si4703_station* — tableau à remplir,
 *                           alloué par l'appelant, taille >= max_stations.
 * @param[in]  max_stations  uint8_t — capacité du tableau stations[].
 * @param[in]  rssi_min      uint8_t — seuil RSSI minimal en dBµV (0–127).
 *                           Les stations avec RSSI < rssi_min sont ignorées.
 * @param[out] found_count   uint8_t* — nombre de stations retenues (sortie).
 *
 * @retval 0        Succès, *found_count indique le nombre de stations trouvées.
 * @retval -EINVAL  stations, found_count est NULL, ou max_stations == 0.
 * @retval <0       Erreur I2C lors de la mise en fréquence initiale.
 */
int si4703_scan_stations(const struct device *dev,
                         struct si4703_station *stations,
                         uint8_t max_stations,
                         uint8_t rssi_min,
                         uint8_t *found_count);

#endif /* SI4703_H */
