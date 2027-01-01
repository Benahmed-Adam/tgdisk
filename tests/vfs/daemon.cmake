# Enchaîne mount, status et unmount sur un dossier local, sans compte Telegram.
# cmake -DTGFS=<exécutable> -DWORK=<dossier de travail, effacé> -P daemon.cmake

foreach(letter Z Y X W V U S R Q P)
  if(NOT EXISTS "${letter}:/")
    set(disk "${letter}:")
    break()
  endif()
endforeach()

file(REMOVE_RECURSE "${WORK}")
file(WRITE "${WORK}/config.toml"
     "mount_point = \"${disk}\"\ndata_dir = \"${WORK}/données\"\ncache_dir = \"${WORK}/cache\"\n")
file(WRITE "${WORK}/été.txt" "bonjour")

# Un échec ne doit pas laisser le disque monté.
macro(stop message)
  execute_process(COMMAND "${TGFS}" --config "${WORK}/config.toml" unmount OUTPUT_QUIET ERROR_QUIET)
  message(FATAL_ERROR "${message}")
endmacro()

set(store --local-store canaux)

function(tgfs expected)
  # Un chemin relatif doit rester valable pour le démon.
  execute_process(COMMAND "${TGFS}" --config config.toml ${store} ${ARGN} WORKING_DIRECTORY "${WORK}"
                  RESULT_VARIABLE code OUTPUT_VARIABLE out ERROR_VARIABLE err ENCODING UTF-8 TIMEOUT 60)
  if(NOT code EQUAL expected)
    stop("tgfs ${ARGN} : code ${code}, attendu ${expected}\n${out}${err}")
  endif()
  set(output "${out}${err}" PARENT_SCOPE)
endfunction()

function(expect text)
  string(FIND "${output}" "${text}" position)
  if(position EQUAL -1)
    stop("« ${text} » attendu dans :\n${output}")
  endif()
endfunction()

tgfs(0 put "${WORK}/été.txt" /Été/)
tgfs(0 status)
expect("Aucun disque monté")
tgfs(0 unmount)
expect("Aucun disque monté")

foreach(pass 1 2)
  tgfs(0 mount)
  expect("Disque : ${disk}")
  file(READ "${disk}/Été/été.txt" content)
  if(NOT content STREQUAL "bonjour")
    stop("contenu lu : ${content}")
  endif()
  tgfs(0 mount)
  expect("Déjà monté")
  tgfs(0 status)
  expect("Telegram : ")
  # Une seule écriture de l'index à la fois.
  tgfs(1 put "${WORK}/été.txt" /b.txt)
  expect("tgfs unmount")
  tgfs(0 ls /été)
  expect("été.txt")
  tgfs(0 unmount)
  expect("Disque démonté")
  if(EXISTS "${disk}/Été")
    stop("le disque est encore là")
  endif()
  # Le verrou est rendu dès la fin de unmount.
  tgfs(0 put "${WORK}/été.txt" "/après-${pass}.txt")
endforeach()

# Sans connexion, le disque se monte quand même : dossiers et contenus en cache restent lisibles.
file(APPEND "${WORK}/config.toml" "[telegram]\ndata_chat_id = -1\nmeta_chat_id = -2\n")
set(store "")
tgfs(0 mount)
file(READ "${disk}/Été/été.txt" content)
if(NOT content STREQUAL "bonjour")
  stop("contenu lu dans le cache : ${content}")
endif()
file(GLOB names RELATIVE "${disk}/" "${disk}/*")
list(LENGTH names count)
if(NOT count EQUAL 3)
  stop("dossier lu sans connexion : ${names}")
endif()
tgfs(0 status)
expect("tgfs login")
tgfs(0 unmount)
set(store --local-store canaux)

# Lettre prise : mount rapporte la raison donnée par le démon.
file(WRITE "${WORK}/config.toml"
     "mount_point = \"C:\"\ndata_dir = \"${WORK}/données\"\ncache_dir = \"${WORK}/cache\"\n")
tgfs(1 mount)
expect("déjà utilisé")
