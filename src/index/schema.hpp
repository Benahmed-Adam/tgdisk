#pragma once

namespace tgfs {

// migrations[n] fait passer la base de la version n à n + 1. Ne jamais modifier une entrée déjà publiée.
inline constexpr const char* migrations[] = {R"(
CREATE TABLE inodes (
  ino         INTEGER PRIMARY KEY,
  parent      INTEGER REFERENCES inodes(ino),
  name        TEXT NOT NULL,             -- casse d'origine, affichée
  name_key    TEXT NOT NULL,             -- forme normalisée, comparée
  kind        INTEGER NOT NULL,          -- 1 = dossier, 2 = fichier
  attributes  INTEGER NOT NULL,
  ctime_ns    INTEGER NOT NULL,
  mtime_ns    INTEGER NOT NULL,
  file_id     BLOB UNIQUE,               -- NULL pour un dossier
  current_gen INTEGER,
  UNIQUE (parent, name_key)
);
INSERT INTO inodes VALUES (1, NULL, '', '', 1, 0, 0, 0, NULL, NULL);

CREATE TABLE generations (
  file_id    BLOB NOT NULL,
  gen        INTEGER NOT NULL,
  size       INTEGER NOT NULL,
  state      TEXT NOT NULL,              -- STAGED, UPLOADING, PUBLISHED, OBSOLETE
  created_ns INTEGER NOT NULL,
  PRIMARY KEY (file_id, gen)
);

CREATE TABLE blocks (
  block_uid    BLOB PRIMARY KEY,
  message_id   INTEGER,                  -- NULL tant que l'envoi n'est pas confirmé
  data_size    INTEGER NOT NULL,
  frame_hashes BLOB NOT NULL             -- 32 octets par trame
);

CREATE TABLE generation_blocks (         -- un bloc peut servir à plusieurs générations
  file_id     BLOB NOT NULL,
  gen         INTEGER NOT NULL,
  block_index INTEGER NOT NULL,
  block_uid   BLOB NOT NULL REFERENCES blocks(block_uid),
  PRIMARY KEY (file_id, gen, block_index),
  FOREIGN KEY (file_id, gen) REFERENCES generations(file_id, gen)
);
CREATE INDEX generation_blocks_uid ON generation_blocks(block_uid);

CREATE TABLE working_copies (
  file_id      BLOB PRIMARY KEY,
  base_gen     INTEGER NOT NULL,
  path         TEXT NOT NULL,            -- fichier dans le staging
  size         INTEGER NOT NULL,
  local_frames BLOB NOT NULL,            -- trames présentes dans la copie
  dirty_blocks BLOB NOT NULL             -- blocs à renvoyer
);

CREATE TABLE journal (
  seq       INTEGER PRIMARY KEY,
  record    BLOB NOT NULL,
  published INTEGER NOT NULL DEFAULT 0
);
)"};

}  // namespace tgfs
