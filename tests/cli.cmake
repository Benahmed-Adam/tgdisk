# Enchaîne les commandes du jalon 1 sur un dossier local, sans compte Telegram.
# cmake -DTGFS=<exécutable> -DWORK=<dossier de travail, effacé> -P cli.cmake

file(REMOVE_RECURSE "${WORK}")
file(WRITE "${WORK}/config.toml" "data_dir = \"${WORK}/données\"\ncache_dir = \"${WORK}/cache\"\n")
file(WRITE "${WORK}/été.txt" "bonjour")

# Lance tgfs, vérifie son code de sortie et laisse ce qu'il a affiché dans `output`.
function(tgfs expected)
  execute_process(COMMAND "${TGFS}" --config "${WORK}/config.toml" ${ARGN}
                  RESULT_VARIABLE code OUTPUT_VARIABLE out ERROR_VARIABLE err ENCODING UTF-8)
  if(NOT code EQUAL expected)
    message(FATAL_ERROR "tgfs ${ARGN} : code ${code}, attendu ${expected}\n${out}${err}")
  endif()
  set(output "${out}${err}" PARENT_SCOPE)
endfunction()

function(expect text)
  string(FIND "${output}" "${text}" position)
  if(position EQUAL -1)
    message(FATAL_ERROR "« ${text} » attendu dans :\n${output}")
  endif()
endfunction()

set(store --local-store "${WORK}/canaux")

tgfs(0 ${store} put "${WORK}/été.txt" /Été/)
tgfs(0 ${store} put "${WORK}/été.txt" /copie.txt)
tgfs(0 ${store} ls)
expect("-  Été/")
expect("7  copie.txt")
tgfs(0 ${store} ls /été)
expect("7  été.txt")

tgfs(1 ${store} bench /copie.txt)
expect("100 Mo")

# Perte de l'index : tout revient depuis META.
file(REMOVE "${WORK}/données/index.db")
tgfs(1 ${store} get /copie.txt "${WORK}/reçu.txt")
tgfs(1 ${store} put "${WORK}/été.txt" /autre.txt)
expect("tgfs rebuild")
tgfs(0 ${store} rebuild)
expect("3 opérations rejouées")
tgfs(0 ${store} get /Été/été.txt "${WORK}/reçu.txt")
file(READ "${WORK}/reçu.txt" content)
if(NOT content STREQUAL "bonjour")
  message(FATAL_ERROR "contenu reçu : ${content}")
endif()
tgfs(1 ${store} get /Été/été.txt "${WORK}/reçu.txt")
expect("existe déjà")
file(MAKE_DIRECTORY "${WORK}/dossier")
tgfs(0 ${store} get /Été/été.txt "${WORK}/dossier")
file(READ "${WORK}/dossier/été.txt" content)
if(NOT content STREQUAL "bonjour")
  message(FATAL_ERROR "contenu reçu dans le dossier : ${content}")
endif()

# Sans dossier local ni session : un message clair, pas de connexion.
tgfs(1 init)
expect("tgfs login")
tgfs(1 ls /absent)
expect("introuvable")
tgfs(1 put "${WORK}/été.txt" /a.txt)
expect("tgfs init")
