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
)",
                                              R"(
DROP TABLE working_copies;

CREATE TABLE staged (                    -- contents waiting to be sent, newer than the current generation
  file     TEXT PRIMARY KEY,             -- name in the staging folder
  ino      INTEGER NOT NULL REFERENCES inodes(ino) ON DELETE CASCADE,
  complete INTEGER NOT NULL,             -- 0 as long as a program may still be writing to it
  size     INTEGER NOT NULL,             -- as of the last close
  mtime_ns INTEGER NOT NULL,
  ready_ns INTEGER NOT NULL,             -- when it may be sent
  UNIQUE (ino, complete)
);

CREATE TABLE staged_blocks (             -- blocks of these contents already sent, or about to be
  ino          INTEGER NOT NULL REFERENCES inodes(ino) ON DELETE CASCADE,
  block_index  INTEGER NOT NULL,
  block_uid    BLOB NOT NULL,
  message_id   INTEGER NOT NULL,         -- 0 until the upload is confirmed
  data_size    INTEGER NOT NULL,
  frame_hashes BLOB NOT NULL,
  PRIMARY KEY (ino, block_index)
);

CREATE INDEX journal_pending ON journal(seq) WHERE published = 0;

ALTER TABLE generations ADD COLUMN obsolete_ns INTEGER;
UPDATE generations SET obsolete_ns = unixepoch() * 1000000000 WHERE state = 'OBSOLETE';
)",
                                              R"(
-- Contents changed in part: their first `base_size` bytes come from the blocks of an older version, except the frames whose
-- bit is set in `frames`.
ALTER TABLE staged ADD COLUMN base_size INTEGER NOT NULL DEFAULT 0;
ALTER TABLE staged ADD COLUMN frames BLOB NOT NULL DEFAULT x'';

CREATE TABLE staged_base (               -- these blocks. A copy: the older version may leave the index before the contents
  file         TEXT NOT NULL REFERENCES staged(file) ON DELETE CASCADE,
  block_index  INTEGER NOT NULL,
  file_id      BLOB NOT NULL,            -- file they were sent for
  block_uid    BLOB NOT NULL,
  message_id   INTEGER NOT NULL,
  data_size    INTEGER NOT NULL,
  frame_hashes BLOB NOT NULL,            -- empty if unknown, or known by the table `blocks`
  PRIMARY KEY (file, block_index)
);
)",
                                              R"(
-- Operation that publishes these contents once they are sent, 0 before: the copy stays until META knows it.
ALTER TABLE staged ADD COLUMN seq INTEGER NOT NULL DEFAULT 0;
)"};

}  // namespace tgdisk
