#pragma once

namespace tgdisk {

// migrations[n] takes the database from version n to n + 1. Never change the tables of a released entry.
inline constexpr const char* migrations[] = {R"(
CREATE TABLE inodes (
  ino         INTEGER PRIMARY KEY,
  parent      INTEGER REFERENCES inodes(ino),
  name        TEXT NOT NULL,             -- original case, displayed
  name_key    TEXT NOT NULL,             -- normalized form, compared
  kind        INTEGER NOT NULL,          -- 1 = folder, 2 = file
  attributes  INTEGER NOT NULL,
  ctime_ns    INTEGER NOT NULL,
  mtime_ns    INTEGER NOT NULL,
  file_id     BLOB UNIQUE,               -- NULL for a folder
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
  message_id   INTEGER,                  -- NULL until the upload is confirmed
  data_size    INTEGER NOT NULL,
  frame_hashes BLOB NOT NULL             -- 32 bytes per frame
);

CREATE TABLE generation_blocks (         -- a block may serve several generations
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
  path         TEXT NOT NULL,            -- file in the staging folder
  size         INTEGER NOT NULL,
  local_frames BLOB NOT NULL,            -- frames present in the copy
  dirty_blocks BLOB NOT NULL             -- blocks to upload again
);

CREATE TABLE journal (
  seq       INTEGER PRIMARY KEY,
  record    BLOB NOT NULL,
  published INTEGER NOT NULL DEFAULT 0
);
)"};

}  // namespace tgdisk
