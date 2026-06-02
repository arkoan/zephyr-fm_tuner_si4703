/**
 * @file app_si4703.h
 * @brief Module applicatif SI4703 — interface publique.
 *
 * Ce module encapsule l'ensemble de la logique applicative liée au tuner FM
 * SI4703 : initialisation, scan de la bande FM, gestion du bouton BOOT,
 * threads RSSI, changement de station et décodage RDS.
 *
 * Il est distinct du driver bas-niveau (drivers/si4703/) qui ne couvre que
 * la communication I2C avec le composant.
 *
 * @par Utilisation typique
 * @code
 *   #include "app_si4703.h"
 *
 *   int main(void) {
 *       if (!start_si4703()) {
 *           LOG_ERR("Démarrage SI4703 échoué");
 *           return -1;
 *       }
 *       // Les threads internes prennent le relais.
 *       return 0;
 *   }
 * @endcode
 */

#ifndef APP_SI4703_H
#define APP_SI4703_H

#include <stdbool.h>

/**
 * @brief Initialise et démarre le tuner FM SI4703.
 *
 * Exécute la séquence complète de démarrage :
 *  1. Vérification de la présence du device SI4703 sur le bus I2C.
 *  2. Mise sous tension (oscillateur, enable, RDS, SEEKTH).
 *  3. Réglage du volume initial.
 *  4. Scan complet de la bande FM 87,5–108 MHz.
 *  5. Accord sur la première station détectée.
 *  6. Activation de l'interruption bouton BOOT.
 *  7. Déblocage des threads internes (RSSI, station, RDS).
 *
 * Après un retour @c true, les trois threads internes sont actifs et
 * fonctionnent de manière autonome. La fonction ne doit être appelée
 * qu'une seule fois au démarrage.
 *
 * @retval true   Initialisation réussie, les threads sont opérationnels.
 * @retval false  Erreur fatale (device manquant, scan vide, accord échoué,
 *                configuration GPIO impossible…).
 */
bool start_si4703(void);

#endif /* APP_SI4703_H */
