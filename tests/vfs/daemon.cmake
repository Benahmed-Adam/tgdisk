# Chains mount, status and unmount on a local folder, without a Telegram account.
# cmake -DTGDISK=<executable> -DWORK=<working folder, erased> -P daemon.cmake

foreach(letter Z Y X W V U S R Q P)
  if(NOT EXISTS "${letter}:/")
    set(disk "${letter}:")
    break()
  endif()
endforeach()

file(REMOVE_RECURSE "${WORK}")
file(WRITE "${WORK}/config.toml"
     "mount_point = \"${disk}\"\ndata_dir = \"${WORK}/dåta\"\ncache_dir = \"${WORK}/cache\"\n")
file(WRITE "${WORK}/café.txt" "welcome")

# A failure must not leave the disk mounted.
macro(stop message)
  execute_process(COMMAND "${TGDISK}" --config "${WORK}/config.toml" unmount OUTPUT_QUIET ERROR_QUIET)
  message(FATAL_ERROR "${message}")
endmacro()

set(store --local-store channels)

function(tgdisk expected)
  # A relative path must stay valid for the daemon.
  execute_process(COMMAND "${TGDISK}" --config config.toml ${store} ${ARGN} WORKING_DIRECTORY "${WORK}"
                  RESULT_VARIABLE code OUTPUT_VARIABLE out ERROR_VARIABLE err ENCODING UTF-8 TIMEOUT 60)
  if(NOT code EQUAL expected)
    stop("tgdisk ${ARGN}: code ${code}, expected ${expected}\n${out}${err}")
  endif()
  set(output "${out}${err}" PARENT_SCOPE)
endfunction()

function(expect text)
  string(FIND "${output}" "${text}" position)
  if(position EQUAL -1)
    stop("\"${text}\" expected in:\n${output}")
  endif()
endfunction()

tgdisk(0 put "${WORK}/café.txt" /Café/)
tgdisk(0 status)
expect("No disk mounted")
tgdisk(0 unmount)
expect("No disk mounted")

foreach(pass 1 2)
  tgdisk(0 mount)
  expect("Disk: ${disk}")
  file(READ "${disk}/Café/café.txt" content)
  if(NOT content STREQUAL "welcome")
    stop("content read: ${content}")
  endif()
  tgdisk(0 mount)
  expect("Already mounted")
  tgdisk(0 status)
  expect("Telegram: ")
  # One writer of the index at a time.
  tgdisk(1 put "${WORK}/café.txt" /b.txt)
  expect("tgdisk unmount")
  tgdisk(0 ls /café)
  expect("café.txt")
  tgdisk(0 unmount)
  expect("Disk unmounted")
  if(EXISTS "${disk}/Café")
    stop("the disk is still there")
  endif()
  # The lock is given back as soon as unmount ends.
  tgdisk(0 put "${WORK}/café.txt" "/after-${pass}.txt")
endforeach()

# Without a connection, the disk still mounts: folders and cached contents stay readable.
file(APPEND "${WORK}/config.toml" "[telegram]\ndata_chat_id = -1\nmeta_chat_id = -2\n")
set(store "")
tgdisk(0 mount)
file(READ "${disk}/Café/café.txt" content)
if(NOT content STREQUAL "welcome")
  stop("content read from the cache: ${content}")
endif()
file(GLOB names RELATIVE "${disk}/" "${disk}/*")
list(LENGTH names count)
if(NOT count EQUAL 3)
  stop("folder read without a connection: ${names}")
endif()
tgdisk(0 status)
expect("tgdisk login")
tgdisk(0 unmount)
set(store --local-store channels)

# Letter taken: mount reports the reason given by the daemon.
file(WRITE "${WORK}/config.toml"
     "mount_point = \"C:\"\ndata_dir = \"${WORK}/dåta\"\ncache_dir = \"${WORK}/cache\"\n")
tgdisk(1 mount)
expect("already in use")
