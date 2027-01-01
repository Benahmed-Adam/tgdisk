# Chains the commands on a local folder, without a Telegram account.
# cmake -DTGDISK=<executable> -DWORK=<working folder, erased> -P cli.cmake

file(REMOVE_RECURSE "${WORK}")
file(WRITE "${WORK}/config.toml" "data_dir = \"${WORK}/dåta\"\ncache_dir = \"${WORK}/cache\"\n")
file(WRITE "${WORK}/café.txt" "welcome")

# Runs tgdisk, checks its exit code and leaves what it printed in `output`.
function(tgdisk expected)
  execute_process(COMMAND "${TGDISK}" --config "${WORK}/config.toml" ${ARGN}
                  RESULT_VARIABLE code OUTPUT_VARIABLE out ERROR_VARIABLE err ENCODING UTF-8)
  if(NOT code EQUAL expected)
    message(FATAL_ERROR "tgdisk ${ARGN}: code ${code}, expected ${expected}\n${out}${err}")
  endif()
  set(output "${out}${err}" PARENT_SCOPE)
endfunction()

function(expect text)
  string(FIND "${output}" "${text}" position)
  if(position EQUAL -1)
    message(FATAL_ERROR "\"${text}\" expected in:\n${output}")
  endif()
endfunction()

set(store --local-store "${WORK}/channels")

tgdisk(0 ${store} put "${WORK}/café.txt" /Café/)
tgdisk(0 ${store} put "${WORK}/café.txt" /copy.txt)
tgdisk(0 ${store} ls)
expect("-  Café/")
expect("7  copy.txt")
tgdisk(0 ${store} ls /café)
expect("7  café.txt")

tgdisk(1 ${store} bench /copy.txt)
expect("100 MB")

# Lost index: everything comes back from META.
file(REMOVE "${WORK}/dåta/index.db")
tgdisk(1 ${store} get /copy.txt "${WORK}/received.txt")
tgdisk(1 ${store} put "${WORK}/café.txt" /other.txt)
expect("tgdisk rebuild")
tgdisk(0 ${store} rebuild)
expect("3 operations replayed")
tgdisk(0 ${store} get /Café/café.txt "${WORK}/received.txt")
file(READ "${WORK}/received.txt" content)
if(NOT content STREQUAL "welcome")
  message(FATAL_ERROR "received content: ${content}")
endif()
tgdisk(1 ${store} get /Café/café.txt "${WORK}/received.txt")
expect("already exists")
file(MAKE_DIRECTORY "${WORK}/folder")
tgdisk(0 ${store} get /Café/café.txt "${WORK}/folder")
file(READ "${WORK}/folder/café.txt" content)
if(NOT content STREQUAL "welcome")
  message(FATAL_ERROR "content received in the folder: ${content}")
endif()

# Without a local folder or a session: a clear message, no connection.
tgdisk(1 init)
expect("tgdisk login")
tgdisk(1 ls /missing)
expect("not found")
tgdisk(1 put "${WORK}/café.txt" /a.txt)
expect("tgdisk init")
