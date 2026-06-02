# drivers — Drivers locaux du projet

Ce répertoire regroupe les drivers développés spécifiquement pour ce projet.
Ils suivent les conventions Zephyr (compatible string, Device Tree, Kconfig)
mais ne font pas partie du dépôt Zephyr officiel.

## Contenu

| Répertoire | Composant                        | Interface | Description                        |
|------------|----------------------------------|-----------|------------------------------------|
| `si4703/`  | Silicon Labs SI4703              | I2C       | Tuner FM 76–108 MHz avec décodage RDS |

## Ajout d'un nouveau driver

1. Créer un sous-répertoire `drivers/<nom>/`.
2. Y placer `<nom>.c`, `<nom>.h`, `Kconfig`, `CMakeLists.txt` et un `readme.md`.
3. Ajouter `add_subdirectory(drivers/<nom>)` dans le `CMakeLists.txt` racine.
4. Référencer le `Kconfig` du driver dans le `Kconfig` racine : `rsource "drivers/<nom>/Kconfig"`.
5. Si le driver nécessite des bindings DTS personnalisés, ajouter le chemin dans
   `CMakeLists.txt` : `list(APPEND DTS_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/drivers/<nom>)`.
