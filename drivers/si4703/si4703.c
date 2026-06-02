#define DT_DRV_COMPAT silabs_si4703
#define SI4703_RDS_PS_LEN 8
#define SI4703_RDS_RT_LEN 64

#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include "si4703.h"
#include "si4703_regs.h"

LOG_MODULE_REGISTER(si4703, CONFIG_SI4703_LOG_LEVEL);

/* ── Structures internes ─────────────────────────────────────────────────── */

/** @brief Configuration statique issue du Device Tree (compile-time). */
struct si4703_config {
  struct i2c_dt_spec i2c;                    /**< Bus I2C et adresse esclave (0x10).        */
  struct gpio_dt_spec reset_gpio;            /**< Broche RESET, actif bas.                  */
  struct gpio_dt_spec sen_gpio;              /**< Broche SEN : sélection mode I2C vs 3-wire.*/
  struct gpio_dt_spec sdio_gpio;             /**< Broche SDIO : forcée bas au reset → I2C.  */
  const struct pinctrl_dev_config *i2c_pcfg; /**< Configuration pinmux du bus I2C.          */
  struct gpio_dt_spec int_gpio;              /**< Broche INT : interruption STC/RDS.        */
};

/** @brief État interne du driver, une instance par composant SI4703. */
struct si4703_data {
  uint16_t regs[16];           /**< Cache local des 16 registres du SI4703.            */
  struct k_mutex lock;         /**< Mutex protégeant tout accès concurrent au bus I2C. */

  struct gpio_callback int_cb; /**< Callback Zephyr enregistré sur la broche INT.      */
  struct k_sem rds_sem;        /**< Signalé à chaque interruption INT (STC ou RDS).    */
  struct k_sem rds_frame_sem;  /**< Signalé quand un PS ou RT complet est disponible.  */

  /** @name Buffers RDS
   *  Suffixe _work : assemblage en cours. Sans suffixe : texte publié.
   *  @{
   */
  char rds_ps[SI4703_RDS_PS_LEN + 1];      /**< PS publié (nom de station).           */
  char rds_rt[SI4703_RDS_RT_LEN + 1];      /**< RT publié (RadioText).                */
  char rds_ps_work[SI4703_RDS_PS_LEN + 1]; /**< PS en cours d'assemblage.             */
  char rds_rt_work[SI4703_RDS_RT_LEN + 1]; /**< RT en cours d'assemblage.             */
  /** @} */

  uint8_t  rds_ps_segments;  /**< Masque des 4 segments PS reçus (complet = 0x0F).    */
  uint16_t rds_rt_segments;  /**< Masque des 16 segments RT reçus (complet = 0xFFFF). */
  bool     rt_ab_valid;      /**< Indique si le flag A/B du RadioText est initialisé. */
  uint8_t  rt_ab_flag;       /**< Valeur courante du flag A/B (détection de changement). */
};

/* ── Helpers RDS (internes) ──────────────────────────────────────────────── */

/**
 * @brief Teste si un caractère est un ASCII imprimable (0x20–0x7E).
 *
 * Utilisé pour valider les caractères RDS avant stockage.
 * Les caractères hors plage (contrôle, étendu) sont rejetés.
 *
 * @param[in] c  char — caractère à tester.
 *
 * @retval true   Le caractère est compris entre 0x20 (espace) et 0x7E (~).
 * @retval false  Le caractère est un code de contrôle ou étendu.
 */
static bool si4703_rds_char_is_printable(char c) {
  return c >= ' ' && c <= '~';
}

/**
 * @brief Initialise un buffer RDS avec des espaces et un null-terminateur.
 *
 * Remplit text[0..len-1] avec des espaces (0x20) puis pose '\\0' en position len.
 * Appelée pour réinitialiser les buffers PS et RT avant un nouvel assemblage.
 *
 * @param[out] text  char* — buffer à initialiser (doit avoir une taille >= len + 1).
 * @param[in]  len   size_t — nombre de caractères à remplir (hors null-terminateur).
 */
static void si4703_rds_clear_work(char *text, size_t len) {
  for (size_t i = 0; i < len; i++) {
    text[i] = ' ';
  }
  text[len] = '\0';
}

/**
 * @brief Copie une chaîne RDS de src vers dst.
 *
 * Copie len + 1 octets (null-terminateur inclus).
 *
 * @param[out] dst  char* — buffer de destination (taille >= len + 1).
 * @param[in]  src  const char* — buffer source.
 * @param[in]  len  size_t — longueur de la chaîne hors null-terminateur.
 */
static void si4703_rds_copy(char *dst, const char *src, size_t len) {
  for (size_t i = 0; i <= len; i++) {
    dst[i] = src[i];
  }
}

/**
 * @brief Compare deux buffers RDS octet par octet.
 *
 * @param[in] a    const char* — premier buffer.
 * @param[in] b    const char* — second buffer.
 * @param[in] len  size_t — nombre d'octets à comparer.
 *
 * @retval true   Les len premiers octets de a et b sont identiques.
 * @retval false  Au moins un octet diffère.
 */
static bool si4703_rds_equals(const char *a, const char *b, size_t len) {
  for (size_t i = 0; i < len; i++) {
    if (a[i] != b[i]) {
      return false;
    }
  }
  return true;
}

/**
 * @brief Publie un texte RDS si son contenu a changé depuis la dernière publication.
 *
 * Compare src avec dst ; si différents, copie src dans dst et donne le sémaphore.
 * Évite de signaler des doublons quand la station répète le même message RDS.
 *
 * @param[in,out] sem  struct k_sem* — sémaphore à signaler si le texte a changé.
 * @param[in,out] dst  char* — texte actuellement publié (mis à jour si changement).
 * @param[in]     src  const char* — nouveau texte à comparer.
 * @param[in]     len  size_t — longueur de la chaîne hors null-terminateur.
 */
static void si4703_rds_publish(struct k_sem *sem, char *dst, const char *src,
                               size_t len) {
  if (!si4703_rds_equals(dst, src, len)) {
    si4703_rds_copy(dst, src, len);
    k_sem_give(sem);
  }
}

/* ── Accès registres I2C (internes) ─────────────────────────────────────── */

/**
 * @brief Lit les 16 registres du SI4703 via I2C et met à jour data->regs.
 *
 * @details
 * Le SI4703 utilise un protocole I2C non standard : en lecture, il commence
 * toujours au registre 0x0A (STATUSRSSI) et boucle modulo 16.
 * Cette fonction reconstruit le tableau data->regs[] indexé par adresse.
 *
 * @note Doit être appelée avec data->lock tenu.
 *
 * @param[in] dev  const struct device* — pointeur sur le device SI4703.
 *
 * @retval 0   Succès, data->regs[] est à jour.
 * @retval <0  Erreur I2C (errno négatif).
 */
static int si4703_read_regs(const struct device *dev) {
  const struct si4703_config *cfg = dev->config;
  struct si4703_data *data = dev->data;
  uint8_t buf[32];

  int ret = i2c_read_dt(&cfg->i2c, buf, sizeof(buf));
  if (ret < 0) {
    return ret;
  }

  for (int i = 0; i < 16; i++) {
    uint8_t reg = (0x0A + i) & 0x0F;
    data->regs[reg] = ((uint16_t)buf[i * 2] << 8) | buf[i * 2 + 1];
  }

  return 0;
}

/**
 * @brief Écrit les registres 0x02 (POWERCFG) à last_reg via I2C.
 *
 * @details
 * Le SI4703 n'accepte en écriture que les registres 0x02–0x07 dans l'ordre
 * croissant depuis 0x02. last_reg doit appartenir à cet intervalle.
 *
 * @note Doit être appelée avec data->lock tenu.
 *
 * @param[in] dev       const struct device* — pointeur sur le device SI4703.
 * @param[in] last_reg  uint8_t — dernier registre à écrire
 *                      (SI4703_REG_POWERCFG à SI4703_REG_TEST1).
 *
 * @retval 0        Succès.
 * @retval -EINVAL  last_reg est hors de la plage [POWERCFG, TEST1].
 * @retval <0       Erreur I2C (errno négatif).
 */
static int si4703_write_regs_until(const struct device *dev, uint8_t last_reg) {
  const struct si4703_config *cfg = dev->config;
  struct si4703_data *data = dev->data;
  uint8_t buf[12];

  if (last_reg < SI4703_REG_POWERCFG || last_reg > SI4703_REG_TEST1) {
    return -EINVAL;
  }

  uint8_t reg_count = last_reg - SI4703_REG_POWERCFG + 1;

  for (int i = 0; i < reg_count; i++) {
    uint8_t reg   = SI4703_REG_POWERCFG + i;
    buf[i * 2]     = data->regs[reg] >> 8;
    buf[i * 2 + 1] = data->regs[reg] & 0xFF;
  }

  return i2c_write_dt(&cfg->i2c, buf, reg_count * 2);
}

/**
 * @brief Écrit les registres 0x02–0x06 (POWERCFG … SYSCONFIG3).
 *
 * Raccourci pour les opérations courantes qui n'accèdent pas à TEST1 (0x07).
 *
 * @note Doit être appelée avec data->lock tenu.
 *
 * @param[in] dev  const struct device* — pointeur sur le device SI4703.
 *
 * @retval 0   Succès.
 * @retval <0  Erreur I2C (errno négatif).
 */
static int si4703_write_regs(const struct device *dev) {
  return si4703_write_regs_until(dev, SI4703_REG_SYSCONFIG3);
}

/* ── Fonctions publiques ─────────────────────────────────────────────────── */

int si4703_dump_regs_verbose(const struct device *dev) {
  struct si4703_data *data = dev->data;
  int ret;

  k_mutex_lock(&data->lock, K_FOREVER);

  ret = si4703_read_regs(dev);
  if (ret < 0) {
    k_mutex_unlock(&data->lock);
    LOG_ERR("Lecture registres échouée : %d", ret);
    return ret;
  }

  LOG_INF("================ SI4703 DUMP ================");
  for (int i = 0; i < 16; i++) {
    LOG_INF("regs[%02X] = 0x%04X (%u)", i, data->regs[i], data->regs[i]);
  }
  LOG_INF("=============================================");

  k_mutex_unlock(&data->lock);
  return 0;
}

int si4703_read_device_id(const struct device *dev, uint16_t *device_id) {
  struct si4703_data *data = dev->data;

  if (device_id == NULL) {
    return -EINVAL;
  }

  k_mutex_lock(&data->lock, K_FOREVER);

  int ret = si4703_read_regs(dev);
  if (ret == 0) {
    *device_id = data->regs[SI4703_REG_DEVICEID];
  }

  k_mutex_unlock(&data->lock);
  return ret;
}

int si4703_enable_rds(const struct device *dev) {
  struct si4703_data *data = dev->data;
  int ret;

  k_mutex_lock(&data->lock, K_FOREVER);

  ret = si4703_read_regs(dev);
  if (ret < 0) {
    goto out;
  }

  /* RDSM = 0 : mode RDS standard (pas le mode verbose étendu). */
  data->regs[SI4703_REG_POWERCFG] &= ~SI4703_POWERCFG_RDSM;

  data->regs[SI4703_REG_SYSCONFIG1] &= ~SI4703_SYSCONFIG1_GPIO2_MASK;
  data->regs[SI4703_REG_SYSCONFIG1] |= SI4703_SYSCONFIG1_RDS |
                                       SI4703_SYSCONFIG1_RDSIEN |
                                       SI4703_SYSCONFIG1_GPIO2_STC_RDS_INT;
  ret = si4703_write_regs(dev);

out:
  k_mutex_unlock(&data->lock);
  return ret;
}

int si4703_read_rds_group(const struct device *dev,
                          struct si4703_rds_group *group) {
  struct si4703_data *data = dev->data;
  int ret;

  if (group == NULL) {
    return -EINVAL;
  }

  k_mutex_lock(&data->lock, K_FOREVER);

  ret = si4703_read_regs(dev);
  if (ret < 0) {
    goto out;
  }

  if (!(data->regs[SI4703_REG_STATUSRSSI] & SI4703_STATUSRSSI_RDSR)) {
    ret = -EAGAIN;
    goto out;
  }

  group->pi = data->regs[SI4703_REG_RDSA];
  group->b  = data->regs[SI4703_REG_RDSB];
  group->c  = data->regs[SI4703_REG_RDSC];
  group->d  = data->regs[SI4703_REG_RDSD];

  uint8_t group_type = (group->b >> 12) & 0x0F;

  if (group_type == 0) {
    /* Groupe 0A/0B : Programme Service (PS), 2 caractères par segment. */
    uint8_t segment = group->b & 0x03;
    char c0 = group->d >> 8;
    char c1 = group->d & 0xFF;

    if (si4703_rds_char_is_printable(c0) && si4703_rds_char_is_printable(c1)) {
      data->rds_ps_work[segment * 2]     = c0;
      data->rds_ps_work[segment * 2 + 1] = c1;
      data->rds_ps_segments |= BIT(segment);

      if (data->rds_ps_segments == 0x0F) {
        si4703_rds_publish(&data->rds_frame_sem, data->rds_ps,
                           data->rds_ps_work, SI4703_RDS_PS_LEN);
      }
    }

  } else if (group_type == 2) {
    /* Groupe 2A/2B : RadioText.
     * Le flag A/B signale un changement de message ; on repart de zéro. */
    bool    version_b = (group->b & BIT(11)) != 0;
    uint8_t ab_flag   = (group->b >> 4) & 0x01;
    uint8_t segment   = group->b & 0x0F;

    if (!data->rt_ab_valid || data->rt_ab_flag != ab_flag) {
      if (data->rds_rt_segments != 0) {
        si4703_rds_copy(data->rds_rt, data->rds_rt_work, SI4703_RDS_RT_LEN);
      }
      si4703_rds_clear_work(data->rds_rt_work, SI4703_RDS_RT_LEN);
      data->rds_rt_segments = 0;
      data->rt_ab_flag  = ab_flag;
      data->rt_ab_valid = true;
    }

    if (version_b) {
      /* Version B : 2 caractères par segment (bloc D uniquement). */
      char c0 = group->d >> 8;
      char c1 = group->d & 0xFF;

      if (segment < 16 && si4703_rds_char_is_printable(c0) &&
          si4703_rds_char_is_printable(c1)) {
        data->rds_rt_work[segment * 2]     = c0;
        data->rds_rt_work[segment * 2 + 1] = c1;
        data->rds_rt_segments |= BIT(segment);

        if (data->rds_rt_segments == 0xFFFF) {
          si4703_rds_publish(&data->rds_frame_sem, data->rds_rt,
                             data->rds_rt_work, SI4703_RDS_RT_LEN);
        }
      }
    } else {
      /* Version A : 4 caractères par segment (blocs C et D). */
      char c0 = group->c >> 8;
      char c1 = group->c & 0xFF;
      char c2 = group->d >> 8;
      char c3 = group->d & 0xFF;

      if (segment < 16 &&
          si4703_rds_char_is_printable(c0) && si4703_rds_char_is_printable(c1) &&
          si4703_rds_char_is_printable(c2) && si4703_rds_char_is_printable(c3)) {
        data->rds_rt_work[segment * 4]     = c0;
        data->rds_rt_work[segment * 4 + 1] = c1;
        data->rds_rt_work[segment * 4 + 2] = c2;
        data->rds_rt_work[segment * 4 + 3] = c3;
        data->rds_rt_segments |= BIT(segment);

        if (data->rds_rt_segments == 0xFFFF) {
          si4703_rds_publish(&data->rds_frame_sem, data->rds_rt,
                             data->rds_rt_work, SI4703_RDS_RT_LEN);
        }
      }
    }
  }

  ret = 0;

out:
  k_mutex_unlock(&data->lock);
  return ret;
}

/**
 * @brief Callback d'interruption GPIO déclenché par la broche INT du SI4703.
 *
 * @details
 * La broche INT est actif bas (front descendant). Elle est levée par le SI4703
 * lors d'un accord/seek terminé (STC=1) ou d'une nouvelle trame RDS disponible
 * (RDSR=1). Ce callback signale rds_sem pour débloquer si4703_wait_rds().
 *
 * @param[in] port  const struct device* — device GPIO (non utilisé).
 * @param[in] cb    struct gpio_callback* — structure de callback Zephyr.
 * @param[in] pins  gpio_port_pins_t — masque des pins ayant déclenché l'IT (non utilisé).
 */
static void si4703_gpio_callback(const struct device *port,
                                 struct gpio_callback *cb,
                                 gpio_port_pins_t pins) {
  struct si4703_data *data = CONTAINER_OF(cb, struct si4703_data, int_cb);

  ARG_UNUSED(port);
  ARG_UNUSED(pins);

  k_sem_give(&data->rds_sem);
}

int si4703_wait_rds(const struct device *dev, k_timeout_t timeout) {
  struct si4703_data *data = dev->data;

  return k_sem_take(&data->rds_sem, timeout);
}

int si4703_read_rds_text(const struct device *dev, struct si4703_rds_text *text,
                         k_timeout_t timeout) {
  struct si4703_data *data = dev->data;
  int ret;

  if (text == NULL) {
    return -EINVAL;
  }

  ret = k_sem_take(&data->rds_frame_sem, timeout);
  if (ret < 0) {
    return ret;
  }

  k_mutex_lock(&data->lock, K_FOREVER);
  si4703_rds_copy(text->ps, data->rds_ps, SI4703_RDS_PS_LEN);
  si4703_rds_copy(text->rt, data->rds_rt, SI4703_RDS_RT_LEN);
  k_mutex_unlock(&data->lock);

  return 0;
}

/**
 * @brief Initialise le driver SI4703 (appelée par le kernel au POST_KERNEL).
 *
 * @details
 * Séquence de sélection du mode I2C :
 *  1. SEN haut (si présent) : sélectionne l'adresse I2C 0x10.
 *  2. SDIO bas open-drain pendant le reset : force le mode I2C
 *     (sans cela, le SI4703 démarrerait en mode 3-wire SPI).
 *  3. RESET haut (100 ms) → bas → relâchement de SDIO.
 *  4. Application du pinmux I2C et configuration à 100 kHz.
 *     Le mode fast (400 kHz) n'est pas supporté par le SI4703.
 *  5. Configuration de l'interruption sur INT (front descendant).
 *
 * @param[in] dev  const struct device* — pointeur sur le device SI4703.
 *
 * @retval 0        Succès, le driver est prêt.
 * @retval -ENODEV  Un périphérique requis (I2C, GPIO) n'est pas disponible.
 * @retval <0       Erreur de configuration GPIO ou I2C.
 */
static int si4703_init(const struct device *dev) {
  const struct si4703_config *cfg = dev->config;
  struct si4703_data *data = dev->data;
  int ret;

  k_mutex_init(&data->lock);
  k_sem_init(&data->rds_sem, 0, 1);
  k_sem_init(&data->rds_frame_sem, 0, 1);
  si4703_rds_clear_work(data->rds_ps,      SI4703_RDS_PS_LEN);
  si4703_rds_clear_work(data->rds_rt,      SI4703_RDS_RT_LEN);
  si4703_rds_clear_work(data->rds_ps_work, SI4703_RDS_PS_LEN);
  si4703_rds_clear_work(data->rds_rt_work, SI4703_RDS_RT_LEN);

  if (!device_is_ready(cfg->i2c.bus)) {
    return -ENODEV;
  }
  if (!gpio_is_ready_dt(&cfg->reset_gpio)) {
    return -ENODEV;
  }
  if (cfg->sen_gpio.port != NULL && !gpio_is_ready_dt(&cfg->sen_gpio)) {
    return -ENODEV;
  }
  if (cfg->sdio_gpio.port != NULL && !gpio_is_ready_dt(&cfg->sdio_gpio)) {
    return -ENODEV;
  }
  if (cfg->int_gpio.port != NULL && !gpio_is_ready_dt(&cfg->int_gpio)) {
    return -ENODEV;
  }

  /* SEN haut : sélectionne l'adresse I2C 0x10 (vs 0x11 si SEN bas). */
  if (cfg->sen_gpio.port != NULL) {
    ret = gpio_pin_configure_dt(&cfg->sen_gpio, GPIO_OUTPUT_ACTIVE);
    if (ret < 0) {
      return ret;
    }
  }

  /* SDIO bas open-drain : force le mode I2C au prochain front de RESET. */
  if (cfg->sdio_gpio.port != NULL) {
    ret = gpio_pin_configure_dt(&cfg->sdio_gpio,
                                GPIO_OUTPUT_INACTIVE | GPIO_OPEN_DRAIN);
    if (ret < 0) {
      return ret;
    }
  }

  k_msleep(100);

  ret = gpio_pin_configure_dt(&cfg->reset_gpio, GPIO_OUTPUT_ACTIVE);
  if (ret < 0) {
    return ret;
  }

  k_msleep(100);

  ret = gpio_pin_set_dt(&cfg->reset_gpio, 0);
  if (ret < 0) {
    return ret;
  }

  k_msleep(100);

  /* SDIO relâché en entrée : libère la ligne pour le bus I2C. */
  if (cfg->sdio_gpio.port != NULL) {
    ret = gpio_pin_configure_dt(&cfg->sdio_gpio, GPIO_INPUT);
    if (ret < 0) {
      return ret;
    }
  }

  (void)pinctrl_apply_state(cfg->i2c_pcfg, PINCTRL_STATE_DEFAULT);

  ret = i2c_configure(cfg->i2c.bus,
                      I2C_MODE_CONTROLLER | I2C_SPEED_SET(I2C_SPEED_STANDARD));
  if (ret < 0) {
    return ret;
  }

  (void)i2c_recover_bus(cfg->i2c.bus);

  if (cfg->int_gpio.port != NULL) {
    ret = gpio_pin_configure_dt(&cfg->int_gpio, GPIO_INPUT);
    if (ret < 0) {
      return ret;
    }

    gpio_init_callback(&data->int_cb, si4703_gpio_callback,
                       BIT(cfg->int_gpio.pin));

    ret = gpio_add_callback(cfg->int_gpio.port, &data->int_cb);
    if (ret < 0) {
      return ret;
    }

    ret = gpio_pin_interrupt_configure_dt(&cfg->int_gpio, GPIO_INT_EDGE_FALLING);
    if (ret < 0) {
      return ret;
    }
  }

  LOG_INF("SI4703 init done");
  return 0;
}

int si4703_power_up(const struct device *dev) {
  struct si4703_data *data = dev->data;
  int ret;

  k_mutex_lock(&data->lock, K_FOREVER);

  ret = si4703_read_regs(dev);
  if (ret < 0) {
    goto out;
  }

  /* L'oscillateur externe doit être activé (XOSCEN) et stabilisé pendant 500 ms
   * avant tout accès aux autres registres (contrainte datasheet SI4703). */
  data->regs[SI4703_REG_TEST1] = 0x8100;
  ret = si4703_write_regs_until(dev, SI4703_REG_TEST1);
  if (ret < 0) {
    goto out;
  }

  k_msleep(500);

  data->regs[SI4703_REG_POWERCFG] |= SI4703_POWERCFG_ENABLE | SI4703_POWERCFG_DMUTE;

  data->regs[SI4703_REG_SYSCONFIG1] &= ~SI4703_SYSCONFIG1_GPIO2_MASK;
  data->regs[SI4703_REG_SYSCONFIG1] |= SI4703_SYSCONFIG1_RDS |
                                       SI4703_SYSCONFIG1_DE  |
                                       SI4703_SYSCONFIG1_RDSIEN |
                                       SI4703_SYSCONFIG1_GPIO2_STC_RDS_INT;

  /* SEEKTH = 0x0C : seuil SNR recommandé par AN232. La valeur par défaut 0x00
   * est trop permissive et arrête le seek sur des porteuses fantômes. */
  data->regs[SI4703_REG_SYSCONFIG2] &= ~SI4703_SYSCONFIG2_SEEKTH_MASK;
  data->regs[SI4703_REG_SYSCONFIG2] |=  SI4703_SYSCONFIG2_SEEKTH(0x0C);

  ret = si4703_write_regs(dev);
  if (ret < 0) {
    goto out;
  }

  k_msleep(110);

  ret = si4703_read_regs(dev);

out:
  k_mutex_unlock(&data->lock);
  return ret;
}

int si4703_set_volume(const struct device *dev, uint8_t volume) {
  struct si4703_data *data = dev->data;
  int ret;

  if (volume > 15) {
    return -EINVAL;
  }

  k_mutex_lock(&data->lock, K_FOREVER);

  ret = si4703_read_regs(dev);
  if (ret < 0) {
    goto out;
  }

  data->regs[SI4703_REG_SYSCONFIG2] &= ~0x000F;
  data->regs[SI4703_REG_SYSCONFIG2] |= SI4703_VOLUME(volume);

  ret = si4703_write_regs(dev);

out:
  k_mutex_unlock(&data->lock);
  return ret;
}

int si4703_get_rssi(const struct device *dev, uint8_t *rssi) {
  struct si4703_data *data = dev->data;
  int ret;

  if (rssi == NULL) {
    return -EINVAL;
  }

  k_mutex_lock(&data->lock, K_FOREVER);

  ret = si4703_read_regs(dev);
  if (ret == 0) {
    *rssi = data->regs[SI4703_REG_STATUSRSSI] & 0x00FF;
  }

  k_mutex_unlock(&data->lock);
  return ret;
}

int si4703_get_reception_status(const struct device *dev, bool *stereo,
                                bool *afc_rail, bool *rds_sync) {
  struct si4703_data *data = dev->data;
  uint16_t status;
  int ret;

  if (stereo == NULL || afc_rail == NULL || rds_sync == NULL) {
    return -EINVAL;
  }

  k_mutex_lock(&data->lock, K_FOREVER);

  ret = si4703_read_regs(dev);
  if (ret == 0) {
    status    = data->regs[SI4703_REG_STATUSRSSI];
    *stereo   = (status & SI4703_STATUSRSSI_ST)    != 0;
    *afc_rail = (status & SI4703_STATUSRSSI_AFCRL) != 0;
    *rds_sync = (status & SI4703_STATUSRSSI_RDSS)  != 0;
  }

  k_mutex_unlock(&data->lock);
  return ret;
}

int si4703_set_frequency(const struct device *dev, uint32_t freq_khz) {
  struct si4703_data *data = dev->data;
  uint16_t chan;
  int ret;

  if (freq_khz < 87500 || freq_khz > 108000) {
    return -EINVAL;
  }

  chan = (freq_khz - 87500) / 100;

  k_mutex_lock(&data->lock, K_FOREVER);

  /* Réinitialisation RDS : la nouvelle station a un PS/RT différent. */
  si4703_rds_clear_work(data->rds_ps,      SI4703_RDS_PS_LEN);
  si4703_rds_clear_work(data->rds_rt,      SI4703_RDS_RT_LEN);
  si4703_rds_clear_work(data->rds_ps_work, SI4703_RDS_PS_LEN);
  si4703_rds_clear_work(data->rds_rt_work, SI4703_RDS_RT_LEN);
  data->rds_ps_segments = 0;
  data->rds_rt_segments = 0;
  data->rt_ab_valid     = false;
  (void)k_sem_take(&data->rds_frame_sem, K_NO_WAIT);

  ret = si4703_read_regs(dev);
  if (ret < 0) {
    goto out;
  }

  data->regs[SI4703_REG_SYSCONFIG2] &=
      ~(SI4703_SYSCONFIG2_BAND_MASK | SI4703_SYSCONFIG2_SPACE_MASK);
  data->regs[SI4703_REG_SYSCONFIG2] |=
      SI4703_SYSCONFIG2_BAND_EUROPE | SI4703_SYSCONFIG2_SPACE_100KHZ;
  data->regs[SI4703_REG_CHANNEL] = SI4703_CHANNEL_TUNE | (chan & 0x03FF);

  ret = si4703_write_regs(dev);
  if (ret < 0) {
    goto out;
  }

  /* Le mutex est tenu pendant les 120 ms d'accord. Des lectures I2C concurrentes
   * (thread RSSI, boucle RDS) pendant cette phase corrompent le SI4703. */
  k_msleep(120);

  ret = si4703_read_regs(dev);
  if (ret < 0) {
    goto clear_tune;
  }

  if (!(data->regs[SI4703_REG_STATUSRSSI] & SI4703_STATUSRSSI_STC)) {
    LOG_WRN("set_frequency : STC non levé après 120 ms");
    ret = -EIO;
  }

clear_tune:
  /* TUNE doit TOUJOURS être effacé, même en cas d'erreur. Sans cela, le SI4703
   * reste bloqué en mode accord et toute opération ultérieure est inopérante. */
  data->regs[SI4703_REG_CHANNEL] &= ~SI4703_CHANNEL_TUNE;
  {
    int r = si4703_write_regs(dev);
    if (ret == 0) {
      ret = r;
    }
  }

out:
  k_mutex_unlock(&data->lock);

  if (ret < 0) {
    return ret;
  }

  /* Attente de la retombée de STC après effacement de TUNE — mutex libéré. */
  k_msleep(20);

  k_mutex_lock(&data->lock, K_FOREVER);
  ret = si4703_read_regs(dev);
  k_mutex_unlock(&data->lock);

  return ret;
}

/* ── Helpers scan (internes) ─────────────────────────────────────────────── */

/**
 * @brief Lit les registres et traite le prochain groupe RDS de type 0 (PS).
 *
 * Vérifie le bit RDSR, filtre les groupes non-type-0, puis extrait deux
 * caractères du bloc D et les stocke dans le buffer de travail PS.
 *
 * @note Doit être appelée avec data->lock tenu.
 *
 * @param[in] dev  const struct device* — pointeur sur le device SI4703.
 *
 * @retval true   Les 4 segments PS ont été reçus : PS complet disponible.
 * @retval false  PS incomplet ou erreur I2C.
 */
static bool si4703_read_ps_locked(const struct device *dev) {
  struct si4703_data *data = dev->data;

  if (si4703_read_regs(dev) < 0) {
    return false;
  }

  if (!(data->regs[SI4703_REG_STATUSRSSI] & SI4703_STATUSRSSI_RDSR)) {
    return false;
  }

  if (((data->regs[SI4703_REG_RDSB] >> 12) & 0x0F) != 0) {
    /* Groupe non-type-0 : retourne l'état actuel du PS sans le modifier. */
    return (data->rds_ps_segments == 0x0F);
  }

  uint8_t segment = data->regs[SI4703_REG_RDSB] & 0x03;
  char c0 = (char)(data->regs[SI4703_REG_RDSD] >> 8);
  char c1 = (char)(data->regs[SI4703_REG_RDSD] & 0xFF);

  if (si4703_rds_char_is_printable(c0) && si4703_rds_char_is_printable(c1)) {
    data->rds_ps_work[segment * 2]     = c0;
    data->rds_ps_work[segment * 2 + 1] = c1;
    data->rds_ps_segments |= BIT(segment);

    if (data->rds_ps_segments == 0x0F) {
      si4703_rds_publish(&data->rds_frame_sem, data->rds_ps,
                         data->rds_ps_work, SI4703_RDS_PS_LEN);
    }
  }

  return (data->rds_ps_segments == 0x0F);
}

/**
 * @brief Effectue un pas de seek vers le haut avec arrêt en limite de bande.
 *
 * @details
 * Configure SEEK=1, SEEKUP=1, SKMODE=1 (arrêt en limite de bande), puis
 * sonde STC toutes les 10 ms sans tenir le mutex entre les lectures.
 * Cette approche est possible pendant le scan car aucun autre thread n'accède
 * à l'I2C à ce moment.
 *
 * @param[in]  dev       const struct device* — pointeur sur le device SI4703.
 * @param[out] freq_khz  uint32_t* — fréquence trouvée en kHz.
 * @param[out] rssi      uint8_t*  — niveau de signal de la station trouvée (dBµV).
 *
 * @retval 0          Une station a été trouvée, *freq_khz et *rssi sont valides.
 * @retval -ENOENT    Limite de bande atteinte (SFBL=1), scan terminé.
 * @retval -ETIMEDOUT STC non levé en 5 s (timeout matériel).
 * @retval <0         Erreur I2C (errno négatif).
 */
static int si4703_seek_one_up(const struct device *dev, uint32_t *freq_khz,
                              uint8_t *rssi) {
  struct si4703_data *data = dev->data;
  int ret;

  k_mutex_lock(&data->lock, K_FOREVER);
  ret = si4703_read_regs(dev);
  if (ret == 0) {
    data->regs[SI4703_REG_POWERCFG] |= SI4703_POWERCFG_SEEK  |
                                       SI4703_POWERCFG_SEEKUP |
                                       SI4703_POWERCFG_SKMODE;
    ret = si4703_write_regs(dev);
  }
  k_mutex_unlock(&data->lock);

  if (ret < 0) {
    return ret;
  }

  bool stc = false;

  for (int i = 0; i < 500 && !stc; i++) {
    k_msleep(10);
    k_mutex_lock(&data->lock, K_FOREVER);
    if (si4703_read_regs(dev) == 0) {
      stc = !!(data->regs[SI4703_REG_STATUSRSSI] & SI4703_STATUSRSSI_STC);
    }
    k_mutex_unlock(&data->lock);
  }

  if (!stc) {
    return -ETIMEDOUT;
  }

  k_mutex_lock(&data->lock, K_FOREVER);

  ret = si4703_read_regs(dev);
  if (ret < 0) {
    k_mutex_unlock(&data->lock);
    return ret;
  }

  bool     sfbl = (data->regs[SI4703_REG_STATUSRSSI] & SI4703_STATUSRSSI_SFBL) != 0;
  uint16_t chan = data->regs[SI4703_REG_READCHAN] & 0x03FF;
  *freq_khz     = 87500U + (uint32_t)chan * 100U;
  *rssi         = (uint8_t)(data->regs[SI4703_REG_STATUSRSSI] & 0x00FF);

  data->regs[SI4703_REG_POWERCFG] &= ~(SI4703_POWERCFG_SEEK  |
                                       SI4703_POWERCFG_SEEKUP |
                                       SI4703_POWERCFG_SKMODE);
  ret = si4703_write_regs(dev);
  k_mutex_unlock(&data->lock);

  if (ret < 0) {
    return ret;
  }

  /* Laisse STC retomber après l'effacement du bit SEEK. */
  k_msleep(30);

  return sfbl ? -ENOENT : 0;
}

int si4703_scan_stations(const struct device *dev,
                         struct si4703_station *stations, uint8_t max_stations,
                         uint8_t rssi_min, uint8_t *found_count) {
  struct si4703_data *data = dev->data;
  uint8_t count = 0;
  int ret;

  if (!stations || !found_count || max_stations == 0) {
    return -EINVAL;
  }

  *found_count = 0;

  ret = si4703_set_frequency(dev, 87500);
  if (ret < 0) {
    return ret;
  }

  while (count < max_stations) {
    uint32_t freq_khz;
    uint8_t  rssi;

    ret = si4703_seek_one_up(dev, &freq_khz, &rssi);
    if (ret == -ENOENT) {
      break;
    }
    if (ret < 0) {
      break;
    }

    if (rssi < rssi_min) {
      LOG_INF("Station ignorée : %u kHz  RSSI=%u < seuil=%u",
              freq_khz, rssi, rssi_min);
      continue;
    }

    stations[count].freq_khz = freq_khz;
    stations[count].rssi     = rssi;
    si4703_rds_clear_work(stations[count].ps, SI4703_RDS_PS_LEN);

    k_mutex_lock(&data->lock, K_FOREVER);
    si4703_rds_clear_work(data->rds_ps,      SI4703_RDS_PS_LEN);
    si4703_rds_clear_work(data->rds_ps_work, SI4703_RDS_PS_LEN);
    data->rds_ps_segments = 0;
    (void)k_sem_take(&data->rds_frame_sem, K_NO_WAIT);
    k_mutex_unlock(&data->lock);

    int64_t deadline = k_uptime_get() + 5000;
    bool    ps_done  = false;

    while (!ps_done && k_uptime_get() < deadline) {
      k_msleep(50);
      k_mutex_lock(&data->lock, K_FOREVER);
      ps_done = si4703_read_ps_locked(dev);
      k_mutex_unlock(&data->lock);
    }

    if (ps_done) {
      k_mutex_lock(&data->lock, K_FOREVER);
      si4703_rds_copy(stations[count].ps, data->rds_ps, SI4703_RDS_PS_LEN);
      k_mutex_unlock(&data->lock);
    }

    LOG_INF("Station %u : %u kHz  RSSI=%u  PS=\"%.8s\"",
            count + 1U, freq_khz, rssi, stations[count].ps);

    count++;
  }

  *found_count = count;
  return 0;
}

/* ── Macro d'instanciation Zephyr ────────────────────────────────────────── */

#define SI4703_DEFINE(inst)                                                    \
  PINCTRL_DT_DEFINE(DT_INST_BUS(inst));                                        \
                                                                               \
  static struct si4703_data si4703_data_##inst;                                \
                                                                               \
  static const struct si4703_config si4703_config_##inst = {                   \
      .i2c        = I2C_DT_SPEC_INST_GET(inst),                                \
      .reset_gpio = GPIO_DT_SPEC_INST_GET(inst, reset_gpios),                  \
      .sen_gpio   = GPIO_DT_SPEC_INST_GET_OR(inst, sen_gpios,  {0}),           \
      .sdio_gpio  = GPIO_DT_SPEC_INST_GET_OR(inst, sdio_gpios, {0}),           \
      .i2c_pcfg   = PINCTRL_DT_DEV_CONFIG_GET(DT_INST_BUS(inst)),              \
      .int_gpio   = GPIO_DT_SPEC_INST_GET_OR(inst, int_gpios,  {0}),           \
  };                                                                           \
                                                                               \
  DEVICE_DT_INST_DEFINE(inst, si4703_init, NULL, &si4703_data_##inst,          \
                        &si4703_config_##inst, POST_KERNEL,                    \
                        CONFIG_KERNEL_INIT_PRIORITY_DEVICE, NULL);

DT_INST_FOREACH_STATUS_OKAY(SI4703_DEFINE)
