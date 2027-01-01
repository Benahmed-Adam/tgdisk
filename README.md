# TgFS

Un canal Telegram privé comme espace de fichiers, sous Windows. La conception complète est dans [docs/conception.pdf](docs/conception.pdf).

## État

| Jalon | Contenu | État |
|---|---|---|
| 1 | `login`, `init`, `put`, `get`, `ls`, `rebuild` | Écrit. Sur le vrai service, un fichier de 2,3 Go envoyé depuis Windows puis récupéré après `rebuild` a un hash identique. |
| 2 | `bench` | Écrit, objectif atteint sur toutes les mesures, en Wi-Fi avec un fichier de 2,3 Go. Les trois dernières : 67 à 69 Mbit/s en lecture suivie, 95 % des sauts sous 0,52 à 0,82 s, et sous 0,96 à 1,76 s pendant une lecture suivie (2,2 s au plus) |
| 3 | Démon `tgfsd`, montage en lecture seule | Écrit et essayé avec Telegram : `T:` apparaît dans l'explorateur, refuse toute écriture, lit à 52 Mbit/s, et 20 sauts ont pris 0,43 s en médiane et 0,83 s au plus. Une vidéo de 5 min lue par ffmpeg reprend en 0,7 à 1,9 s après un saut. Une lecture suivie s'est arrêtée 15 s une seule fois, cause inconnue, non reproduite. Texte et vidéo s'ouvrent par double-clic dans l'explorateur. |
| 4 à 6 | Écriture, staging persistant, `verify`, `gc`, `takeover` | À faire |

## Compiler

Il faut CMake 3.25, un compilateur C++20 avec `std::format` et [vcpkg](https://learn.microsoft.com/vcpkg/get_started/get-started), dont le dossier est donné par `VCPKG_ROOT`. La première configuration compile aussi les dépendances, dont TDLib : compter une demi-heure. Définir `VCPKG_MAX_CONCURRENCY=4` si la mémoire manque.

Il faut aussi les Build Tools de Visual Studio, qui contiennent vcpkg, et [WinFsp](https://github.com/winfsp/winfsp/releases/latest), installé avec « Core » et « Developer » :

```powershell
$env:VCPKG_ROOT = "C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\VC\vcpkg"
cmake --preset windows
cmake --build --preset windows
ctest --preset windows
```

Les programmes `tgfs.exe` et `tgfsd.exe` sont alors dans `build/windows/RelWithDebInfo`.

## Première utilisation

1. Utiliser un compte Telegram dédié, et garder une autre copie des fichiers.
2. Créer un `api_id` avec ce compte sur <https://my.telegram.org>.
3. `tgfs login` demande l'`api_id`, le numéro et le code reçu, puis enregistre la session.
4. `tgfs init` crée les canaux privés « TgFS DATA » et « TgFS META », ou retrouve ceux du compte.

```sh
tgfs put vacances.mp4 /Vidéos/
tgfs ls /Vidéos
tgfs get /Vidéos/vacances.mp4 copie.mp4
tgfs rebuild        # index perdu, ou compte utilisé depuis une autre machine
tgfs bench /Vidéos/vacances.mp4    # débit et latence des sauts, sur un fichier d'au moins 100 Mo
```

## Le disque

Il faut [WinFsp](https://github.com/winfsp/winfsp/releases/latest), avec « Core » seulement.

```powershell
tgfs mount      # lance le démon tgfsd et monte T:, en lecture seule
tgfs status     # connexion et cache
tgfs unmount    # démonte et arrête le démon
```

- Lancer `tgfs mount` sans droits d'administrateur, sinon l'explorateur ne verrait pas le disque.
- Tant que le disque est monté, `put`, `get`, `rebuild`, `bench`, `login` et `init` sont refusés : une seule commande utilise l'index à la fois. `ls` reste possible.
- Le disque se monte même sans réseau. Les dossiers et les contenus déjà dans le cache restent lisibles, le reste donne une erreur après 30 s.
- Les miniatures obligent l'explorateur à télécharger le début de chaque image ou vidéo affichée. Windows ne sait pas les couper pour un seul disque : choisir l'affichage « Détails » dans `T:`, ou cocher « Toujours afficher des icônes, jamais des miniatures » dans les options des dossiers, ce qui vaut pour tous les disques.
- Journal du démon : `%LOCALAPPDATA%\TgFS\data\tgfsd.log`. Il note toute lecture de Telegram de plus de 3 s, avec l'étape qui a pris du temps.

WinFsp - Windows File System Proxy, Copyright (C) Bill Zissimopoulos : <https://github.com/winfsp/winfsp>

## Sessions et essais

Le dossier de session donne accès au compte Telegram. Il reste dans le dossier de données de l'utilisateur, hors du dépôt.

`--local-store <dossier>` remplace Telegram par un dossier, pour essayer sans compte. Ajouter `--config <fichier>` avec un autre `data_dir` pour ne pas toucher au vrai index. Les réglages sont décrits dans [config/tgfs.example.toml](config/tgfs.example.toml).

## Écarts avec la conception

- Windows seulement, décidé le 1er janvier 2027.
- `BlockStore` a une méthode `list()` : `rebuild` doit énumérer les blocs de DATA pour trouver les absents et les orphelins.
- Chaque opération du journal porte aussi `time_ns`, et `publish` porte `mtime_ns`. Sans eux, un `rebuild` perdrait les dates.
- `tgfs put` refuse d'écrire si META a avancé sans l'index local, et demande un `rebuild`. Deux machines ne peuvent donc pas bifurquer le journal en écrivant l'une après l'autre.
- Les noms se comparent sans casse par repli simple de chaque caractère, comme NTFS : `ß` et `ss` restent deux noms différents.
- `tgfs bench` lit un fichier déjà envoyé, donné en argument. Il ne mesure pas l'envoi. Il mesure aussi les sauts pendant une lecture suivie, comme quand une vidéo est lue d'avance.
- La lecture anticipée part par requêtes de 8 trames au plus : une application qui attend une trame déjà en route ne patiente pas pour les 32.
- Quatre téléchargements au plus à la fois, dont deux pour la lecture anticipée. TDLib ne suit qu'une plage par fichier : sur un même bloc, une lecture demandée par une application attend la fin de la requête en cours, puis passe devant les lectures anticipées. Elle ne l'interrompt jamais : TDLib coupe sa connexion quand trop de données abandonnées lui arrivent, et les autres lectures de cette connexion attendent alors plus de 60 s.
- Le cache revérifie le hash d'une trame à chaque lecture sur le disque.
- En lecture seule, le disque affiche 0 octet libre, comme un DVD. L'espace libre du staging sera affiché quand l'écriture existera.
- Le démon rattrape META au montage seulement : ce qu'une autre machine envoie ensuite apparaît au montage suivant.
- Pas encore de checkpoint : `rebuild` relit tout le journal.
