/* SPDX-FileCopyrightText: 2004 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup blenloader
 */

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fcntl.h>

/* open/close */
#ifndef _WIN32
#  include <unistd.h>
#else
#  include <io.h>
#endif

#include "MEM_guardedalloc.h"

#include "DNA_listBase.h"

#include "BLI_implicit_sharing.hh"
#include "BLI_listbase.h"

#include "BLO_core_bhead.hh"
#include "BLO_readfile.hh"
#include "BLO_undofile.hh"

#include "BKE_lib_id.hh"
#include "BKE_main.hh"
#include "BKE_undo_system.hh"

#include "BLI_strict_flags.h" /* IWYU pragma: keep. Keep last. */

#include "writefile.hh"

namespace blender {

/* **************** support for memory-write, for undo buffers *************** */

void BLO_memfile_free(MemFile *memfile)
{
  while (MemFileChunk *chunk = static_cast<MemFileChunk *>(BLI_pophead(&memfile->chunks))) {
    if (chunk->is_identical == false) {
      MEM_delete(chunk->buf);
    }
    MEM_delete(chunk);
  }
  MEM_SAFE_DELETE(memfile->shared_storage);
  memfile->size = 0;
}

MemFileSharedStorage::~MemFileSharedStorage()
{
  for (const ImplicitSharingInfoAndData &data : sharing_info_by_address_id.values()) {
    /* Removing the user makes sure shared data is freed when the undo step was its last owner. */
    data.sharing_info->remove_user_and_delete_if_last();
  }
}

void BLO_memfile_merge(MemFile *first, MemFile *second)
{
  /* We use this mapping to store the memory buffers from second memfile chunks which are not owned
   * by it (i.e. shared with some previous memory steps). */
  Map<const char *, MemFileChunk *> buffer_to_second_memchunk;

  /* First, detect all memchunks in second memfile that are not owned by it. */
  for (MemFileChunk &sc : second->chunks) {
    if (sc.is_identical) {
      buffer_to_second_memchunk.add(sc.buf, &sc);
    }
  }

  /* Now, check all chunks from first memfile (the one we are removing), and if a memchunk owned by
   * it is also used by the second memfile, transfer the ownership. */
  for (MemFileChunk &fc : first->chunks) {
    if (!fc.is_identical) {
      if (MemFileChunk *sc = buffer_to_second_memchunk.lookup_default(fc.buf, nullptr)) {
        BLI_assert(sc->is_identical);
        sc->is_identical = false;
        fc.is_identical = true;
      }
      /* Note that if the second memfile does not use that chunk, we assume that the first one
       * fully owns it without sharing it with any other memfile, and hence it should be freed with
       * it. */
    }
  }

  BLO_memfile_free(first);
}

void BLO_memfile_clear_future(MemFile *memfile)
{
  for (MemFileChunk &chunk : memfile->chunks) {
    chunk.is_identical_future = false;
  }
}

void BLO_memfile_write_init(WriteData *wd,
                            MemFileWriteData *mem_data,
                            MemFile *written_memfile,
                            MemFile *reference_memfile)
{
  wd->use_memfile = true;

  mem_data->written_memfile = written_memfile;
  mem_data->reference_memfile = reference_memfile;
  mem_data->reference_current_chunk = reference_memfile ? static_cast<MemFileChunk *>(
                                                              reference_memfile->chunks.first) :
                                                          nullptr;

  /* If we have a reference memfile, we generate a mapping between the session_uid's of the
   * IDs stored in that previous undo step, and its first matching memchunk. This will allow
   * us to easily find the existing undo memory storage of IDs even when some re-ordering in
   * current Main data-base broke the order matching with the memchunks from previous step.
   */
  if (reference_memfile != nullptr) {
    uint current_session_uid = MAIN_ID_SESSION_UID_UNSET;
    for (MemFileChunk &mem_chunk : reference_memfile->chunks) {
      if (!ELEM(mem_chunk.id_session_uid, MAIN_ID_SESSION_UID_UNSET, current_session_uid)) {
        current_session_uid = mem_chunk.id_session_uid;
        mem_data->id_session_uid_mapping.add_new(current_session_uid, &mem_chunk);
      }
    }
  }
}

void BLO_memfile_write_finalize(WriteData * /*wd*/, MemFileWriteData *mem_data)
{
  mem_data->id_session_uid_mapping.clear();
}

void BLO_memfile_chunk_add(MemFileWriteData *mem_data, const char *buf, size_t size)
{
  MemFile *memfile = mem_data->written_memfile;
  MemFileChunk **compchunk_step = &mem_data->reference_current_chunk;

  MemFileChunk *curchunk = MEM_new_uninitialized<MemFileChunk>("MemFileChunk");
  curchunk->size = size;
  curchunk->buf = nullptr;
  curchunk->is_identical = false;
  /* This is unsafe in the sense that an app handler or other code that does not
   * perform an undo push may make changes after the last undo push that
   * will then not be undo. Though it's not entirely clear that is wrong behavior. */
  curchunk->is_identical_future = true;
  curchunk->id_session_uid = mem_data->current_id_session_uid;
  BLI_addtail(&memfile->chunks, curchunk);

  /* we compare compchunk with buf */
  if (*compchunk_step != nullptr) {
    MemFileChunk *compchunk = *compchunk_step;
    if (compchunk->size == curchunk->size) {
      if (memcmp(compchunk->buf, buf, size) == 0) {
        curchunk->buf = compchunk->buf;
        curchunk->is_identical = true;
        compchunk->is_identical_future = true;
      }
    }
    *compchunk_step = static_cast<MemFileChunk *>(compchunk->next);
  }

  /* not equal... */
  if (curchunk->buf == nullptr) {
    char *buf_new = MEM_new_array_uninitialized<char>(size, "Chunk buffer");
    memcpy(buf_new, buf, size);
    curchunk->buf = buf_new;
    memfile->size += size;
  }
}

Main *BLO_memfile_main_get(MemFile *memfile, Main *bmain, Scene **r_scene)
{
  Main *bmain_undo = nullptr;
  BlendFileReadParams read_params{};
  BlendFileData *bfd = BLO_read_from_memfile(
      bmain, BKE_main_blendfile_path(bmain), memfile, &read_params, nullptr);

  if (bfd) {
    bmain_undo = bfd->main;
    if (r_scene) {
      *r_scene = bfd->curscene;
    }

    MEM_delete(bfd);
  }

  return bmain_undo;
}

struct MemFileReader : UndoReader {
  MemFileChunk *peek_end_chunk;
  size_t peek_offset;
  size_t peek_bytes;
  size_t position;
  size_t chunk_start;
  MemFileChunk *chunk;
  MemFileChunk *payload_chunk;
  size_t payload_chunk_start;
};

static off64_t undo_seek(FileReader *reader, off64_t offset, int whence)
{
  auto *undo = static_cast<MemFileReader *>(reinterpret_cast<UndoReader *>(reader));
  if (whence == SEEK_CUR) {
    if (offset < -reader->offset || offset > INT64_MAX - reader->offset) {
      return -1;
    }
    offset += reader->offset;
  }
  else if (whence != SEEK_SET || offset < 0) {
    return -1;
  }
  if (uint64_t(offset) > SIZE_MAX) {
    return -1;
  }

  MemFileChunk *const previous_chunk = undo->chunk;
  const size_t previous_chunk_start = undo->chunk_start;
  /* Keep the last chunk as the cursor at EOF so a later backward seek can use prev. */
  if (undo->chunk == nullptr) {
    undo->chunk = static_cast<MemFileChunk *>(undo->memfile->chunks.first);
    undo->chunk_start = 0;
  }
  const size_t target = size_t(offset);
  while (target < undo->chunk_start) {
    undo->chunk = static_cast<MemFileChunk *>(undo->chunk->prev);
    undo->chunk_start -= undo->chunk->size;
  }
  while (undo->chunk && target - undo->chunk_start >= undo->chunk->size && undo->chunk->next) {
    undo->chunk_start += undo->chunk->size;
    undo->chunk = static_cast<MemFileChunk *>(undo->chunk->next);
  }
  if (target - undo->chunk_start > (undo->chunk ? undo->chunk->size : 0)) {
    undo->chunk = previous_chunk;
    undo->chunk_start = previous_chunk_start;
    return -1;
  }
  undo->peek_bytes = 0;
  undo->position = target;
  reader->offset = offset;
  return offset;
}

static int64_t undo_read(FileReader *reader, void *buffer, size_t size)
{
  auto *undo = static_cast<MemFileReader *>(reinterpret_cast<UndoReader *>(reader));
  size_t &seek = undo->position;
  size_t &offset = undo->chunk_start;
  MemFileChunk *&chunk = undo->chunk;
  size_t chunkoffset, readsize, totread;

  undo->memchunk_identical = true;
  undo->peek_bytes = 0;

  if (size == 0) {
    return 0;
  }

  if (seek != size_t(undo->reader.offset)) {
    const size_t target = size_t(reader->offset);
    if (seek == SIZE_MAX || target < offset) {
      chunk = static_cast<MemFileChunk *>(undo->memfile->chunks.first);
      offset = 0;
    }

    while (chunk && target - offset >= chunk->size) {
      offset += chunk->size;
      chunk = static_cast<MemFileChunk *>(chunk->next);
    }
    seek = target;
  }

  if (chunk) {
    totread = 0;

    do {
      /* First check if it's on the end if current chunk. */
      if (seek - offset == chunk->size) {
        if (reader->seek == undo_seek && chunk->next == nullptr) {
          return int64_t(totread);
        }
        offset += chunk->size;
        chunk = static_cast<MemFileChunk *>(chunk->next);
      }

      /* Debug, should never happen. */
      if (chunk == nullptr) {
        printf("illegal read, chunk zero\n");
        return 0;
      }

      chunkoffset = seek - offset;
      readsize = size - totread;

      /* Data can be spread over multiple chunks, so clamp size
       * to within this chunk, and then it will read further in
       * the next chunk. */
      if (chunkoffset + readsize > chunk->size) {
        readsize = chunk->size - chunkoffset;
      }

      if (buffer != nullptr) {
        memcpy(POINTER_OFFSET(buffer, totread), chunk->buf + chunkoffset, readsize);
      }
      totread += readsize;
      undo->reader.offset += off64_t(readsize);
      seek += readsize;

      /* `is_identical` of current chunk represents whether it changed compared to previous undo
       * step. this is fine in redo case, but not in undo case, where we need an extra flag
       * defined when saving the next (future) step after the one we want to restore, as we are
       * supposed to 'come from' that future undo step, and not the one before current one. */
      undo->memchunk_identical &= undo->undo_direction == STEP_REDO ? chunk->is_identical :
                                                                      chunk->is_identical_future;
    } while (totread < size);

    return int64_t(totread);
  }

  return 0;
}

bool BLO_memfile_try_peek_identical_id_run(FileReader *reader,
                                           uint *r_uid,
                                           BHead *r_first_bhead,
                                           size_t *r_run_bytes)
{
  if (reader->seek != undo_seek) {
    return false;
  }
  auto *undo = static_cast<MemFileReader *>(reinterpret_cast<UndoReader *>(reader));
  undo->peek_bytes = 0;
  if (undo->position != size_t(reader->offset) || !undo->chunk) {
    return false;
  }

  MemFileChunk *first = undo->chunk;
  if (undo->position - undo->chunk_start == first->size) {
    first = static_cast<MemFileChunk *>(first->next);
  }
  else if (undo->position != undo->chunk_start) {
    return false;
  }
  if (!first || first->size < sizeof(LargeBHead8) ||
      first->id_session_uid == MAIN_ID_SESSION_UID_UNSET)
  {
    return false;
  }

  const uint uid = first->id_session_uid;
  const auto *prev = static_cast<const MemFileChunk *>(first->prev);
  if (prev && prev->id_session_uid == uid) {
    return false;
  }

  size_t bytes = 0;
  MemFileChunk *chunk = first;
  do {
    if (!(undo->undo_direction == STEP_REDO ? chunk->is_identical : chunk->is_identical_future)) {
      return false;
    }
    bytes += chunk->size;
    chunk = static_cast<MemFileChunk *>(chunk->next);
  } while (chunk && chunk->id_session_uid == uid);
  /* An ID run must be followed by at least the end-of-file block. */
  if (!chunk) {
    return false;
  }

  LargeBHead8 header;
  memcpy(&header, first->buf, sizeof(header));
  r_first_bhead->code = header.code;
  r_first_bhead->SDNAnr = header.SDNAnr;
  r_first_bhead->old = reinterpret_cast<const void *>(uintptr_t(header.old));
  r_first_bhead->len = header.len;
  r_first_bhead->nr = header.nr;
  *r_uid = uid;
  *r_run_bytes = bytes;
  undo->peek_end_chunk = chunk;
  undo->peek_offset = undo->position;
  undo->peek_bytes = bytes;
  return true;
}

bool BLO_memfile_advance_identical_id_run(FileReader *reader, const size_t run_bytes)
{
  if (reader->seek != undo_seek) {
    return false;
  }
  auto *undo = static_cast<MemFileReader *>(reinterpret_cast<UndoReader *>(reader));
  if (!undo->peek_bytes || run_bytes != undo->peek_bytes ||
      size_t(reader->offset) != undo->peek_offset)
  {
    return false;
  }
  undo->chunk = undo->peek_end_chunk;
  undo->chunk_start = undo->position = undo->peek_offset + run_bytes;
  undo->payload_chunk = undo->chunk;
  undo->payload_chunk_start = undo->chunk_start;
  reader->offset = off64_t(undo->position);
  undo->peek_bytes = 0;
  return true;
}

bool BLO_memfile_skip_and_check_identical(FileReader *reader, size_t len, bool *r_is_identical)
{
  BLI_assert(reader->seek == undo_seek);
  const int64_t skipped = undo_read(reader, nullptr, len);
  *r_is_identical = reinterpret_cast<UndoReader *>(reader)->memchunk_identical;
  return skipped == int64_t(len);
}

int64_t BLO_memfile_read_at(FileReader *reader, off64_t offset, void *buffer, size_t size)
{
  if (offset < 0 || uint64_t(offset) > SIZE_MAX || size > INT64_MAX) {
    return -1;
  }
  if (size == 0) {
    return 0;
  }

  auto *undo = static_cast<MemFileReader *>(reinterpret_cast<UndoReader *>(reader));
  MemFileChunk *&chunk = undo->payload_chunk;
  size_t &chunk_start = undo->payload_chunk_start;
  if (chunk == nullptr) {
    chunk = static_cast<MemFileChunk *>(undo->memfile->chunks.first);
  }

  const size_t target = size_t(offset);
  while (target < chunk_start) {
    chunk = static_cast<MemFileChunk *>(chunk->prev);
    chunk_start -= chunk->size;
  }

  size_t bytes_read = 0;
  size_t chunk_offset = target - chunk_start;
  while (chunk && bytes_read < size) {
    if (chunk_offset < chunk->size) {
      const size_t bytes_to_copy = std::min(size - bytes_read, chunk->size - chunk_offset);
      memcpy(POINTER_OFFSET(buffer, bytes_read), chunk->buf + chunk_offset, bytes_to_copy);
      bytes_read += bytes_to_copy;
      chunk_offset += bytes_to_copy;
    }
    if (bytes_read == size || chunk->next == nullptr) {
      break;
    }
    chunk_offset -= chunk->size;
    chunk_start += chunk->size;
    chunk = static_cast<MemFileChunk *>(chunk->next);
  }
  return int64_t(bytes_read);
}

static void undo_close(FileReader *reader)
{
  MEM_delete(static_cast<MemFileReader *>(reinterpret_cast<UndoReader *>(reader)));
}

FileReader *BLO_memfile_new_filereader(MemFile *memfile, int undo_direction)
{
  auto *undo = MEM_new_zeroed<MemFileReader>(__func__);

  undo->memfile = memfile;
  undo->undo_direction = undo_direction;
  undo->position = SIZE_MAX;

  undo->reader.read = undo_read;
  undo->reader.seek = undo_seek;
  undo->reader.close = undo_close;

  return &undo->reader;
}

}  // namespace blender
