# src — Code applicatif

Ce répertoire contient le code principal de l'application `radio_reveil`.

## Structure

| Fichier          | Rôle                                                              |
|------------------|-------------------------------------------------------------------|
| `main.c`         | Point d'entrée Zephyr — orchestre le démarrage des modules        |
| `app_si4703.h`   | Interface publique du module applicatif SI4703                    |
| `app_si4703.c`   | Implémentation du module applicatif SI4703                        |

---

## main.c

`main()` est intentionnellement minimal. Il appelle successivement les
fonctions d'initialisation de chaque module applicatif et retourne `-1` si
l'un d'eux échoue.

```c
int main(void) {
    if (!start_si4703()) { ... return -1; }
    // futurs modules ici
    return 0;
}
```

**Pour ajouter un nouveau module** :
1. Créer `src/app_<module>.h` et `src/app_<module>.c`.
2. Déclarer `bool start_<module>(void)` dans le header.
3. Inclure le header dans `main.c` et appeler `start_<module>()`.
4. Ajouter `src/app_<module>.c` dans `CMakeLists.txt`.

---

## app_si4703.h / app_si4703.c

Encapsule toute la logique applicative du tuner FM SI4703.
Le driver bas-niveau (`drivers/si4703/`) n'est pas modifié.

### Fonction publique

| Fonction          | Retour  | Description                                      |
|-------------------|---------|--------------------------------------------------|
| `start_si4703()`  | `bool`  | Initialise le SI4703 et démarre les threads      |

### Séquence d'initialisation de `start_si4703()`

1. Vérification de la présence du device SI4703 sur le bus I2C (`si4703_read_device_id`).
2. Mise sous tension : oscillateur, enable, RDS, SEEKTH (`si4703_power_up`).
3. Réglage du volume initial à 5/15 (`si4703_set_volume`).
4. Scan complet de la bande FM 87,5–108 MHz, seuil RSSI ≥ 10 dBµV (`si4703_scan_stations`).
5. Accord sur la première station détectée (`si4703_set_frequency`).
6. Activation de l'interruption bouton BOOT (après le scan, voir note ci-dessous).
7. Déblocage de `radio_ready_sem` × 3 pour les trois threads.

> **Pourquoi activer le bouton après le scan ?**
> Un appui accidentel pendant le scan signalerait `btn_sem` avant que
> `station_thread` ne soit prêt à le consommer, provoquant un changement
> de station immédiat au démarrage.

### Threads internes

| Thread            | Priorité           | Rôle                                              |
|-------------------|--------------------|---------------------------------------------------|
| `rssi_tid`        | `K_PRIO_PREEMPT(10)` | Lit et logue le RSSI toutes les secondes        |
| `station_tid`     | `K_PRIO_PREEMPT(7)`  | Change de station sur appui du bouton BOOT      |
| `rds_tid`         | `K_PRIO_PREEMPT(8)`  | Décode et affiche les trames RDS (PS + RT)      |

Tous les threads bloquent sur `radio_ready_sem` jusqu'à la fin de l'initialisation.

### Constantes configurables

| Constante       | Valeur par défaut | Description                               |
|-----------------|-------------------|-------------------------------------------|
| `MAX_STATIONS`  | `40`              | Capacité du tableau de stations           |
| `INITIAL_VOLUME`| `5`               | Volume initial (0–15)                     |
| `SCAN_RSSI_MIN` | `10`              | Seuil RSSI minimal en dBµV pour le scan   |
| `BOOT_BTN_PIN`  | `0`               | Broche GPIO du bouton BOOT                |

---

## Dépendances

- Driver SI4703 : `drivers/si4703/` (API `si4703.h`)
- Nœud Device Tree : `si4703` et `gpio0` définis dans `app.overlay`
- Zephyr : `device`, `gpio`, `kernel`, `logging`
