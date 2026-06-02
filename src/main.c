/**
 * @file main.c
 * @brief Point d'entrée de l'application radio_reveil.
 *
 * Ce fichier orchestre le démarrage des modules applicatifs. Chaque module
 * expose une fonction d'initialisation qui retourne @c true en cas de succès.
 * Les threads propres à chaque module sont définis dans leurs fichiers sources
 * respectifs et démarrent automatiquement après l'appel d'initialisation.
 *
 * @par Ajouter un nouveau module
 * 1. Créer @c src/app_<module>.h et @c src/app_<module>.c.
 * 2. Déclarer la fonction d'init : @c bool start_<module>(void).
 * 3. Inclure le header ici et appeler @c start_<module>() dans @c main().
 * 4. Ajouter @c src/app_<module>.c à @c CMakeLists.txt.
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include "app_si4703.h"

LOG_MODULE_REGISTER(app, LOG_LEVEL_INF);

/**
 * @brief Point d'entrée de l'application Zephyr.
 *
 * Initialise les modules applicatifs dans l'ordre. En cas d'erreur d'un
 * module, l'application s'arrête avec un code de retour non nul.
 * Après un retour @c 0, les threads des modules prennent le relais.
 *
 * @retval  0  Démarrage réussi — les threads applicatifs sont actifs.
 * @retval -1  Erreur d'initialisation d'un module.
 */
int main(void)
{
    if (!start_si4703()) {
        LOG_ERR("Démarrage du SI4703 échoué — arrêt.");
        return -1;
    }

    return 0;
}
