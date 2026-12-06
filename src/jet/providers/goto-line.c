#include <wchar.h>
#include <assert.h>

#include "../provider.h"
#include "../editor.h"
#include "../buffer.h"
#include "../common.h"
#include "../config.h"
#include "shl/shl-log.h"

static PaletteOptions get_opts(Editor *editor, WideStr content) {
  WideStrs strs = {0};

  MainBuffer *main_buffer =
    editor->main_buffers.items +
    editor->current_main_buffer_index;
  u32 num_buffer[64];
  for (u32 i = 0; i < buffer_get_rows(&main_buffer->buffer); ++i) {
    static_assert(sizeof(u32) == sizeof(wchar_t));
    u32 num_len = swprintf((i32 *) num_buffer, sizeof(num_buffer), L"%u", i + 1);
    WideStr num = { num_buffer, num_len };
    WideStr line = buffer_get_line(&main_buffer->buffer, i);
    if (wide_str_begins_with(num, content) ||
        wide_str_begins_with(line, content)) {
      WideStr str;
      str.len = num.len + 2 + line.len;
      str.ptr = malloc(str.len * sizeof(*str.ptr));
      memcpy(str.ptr, num.ptr, num.len * sizeof(*num.ptr));
      str.ptr[num.len] = U':';
      str.ptr[num.len + 1] = U' ';
      memcpy(str.ptr + num.len + 2,
             line.ptr,
             line.len * sizeof(*line.ptr));
      DA_APPEND(strs, str);
    }
  }

  PaletteOptions result;
  result.len = strs.len;
  result.cap = result.len;
  result.items = malloc(result.cap * sizeof(*result.items));
  for (u32 i = 0; i < strs.len; ++i) {
    result.items[i].name = strs.items[i];
    destructurize_color(&result.items[i].bg_r,
                        &result.items[i].bg_g,
                        &result.items[i].bg_b,
                        BG_COLOR);
    destructurize_color(&result.items[i].fg_r,
                        &result.items[i].fg_g,
                        &result.items[i].fg_b,
                        FG_COLOR);
  }
  if (strs.items)
    free(strs.items);

  return result;
}

static void free_opts(PaletteOptions options) {
  for (u32 i = 0; i < options.len; ++i)
    free(options.items[i].name.ptr);
  if (options.len > 0)
    free(options.items);
}

static bool execute(Editor *editor, PaletteOptions options, u32 index) {
  MainBuffer *main_buffer =
    editor->main_buffers.items +
    editor->current_main_buffer_index;

  WideStr str = options.items[index].name;
  u32 row = 0;

  for (u32 i = 0; str.ptr[i] != U':'; ++i) {
    row *= 10;
    row += str.ptr[i] - U'0';
  }

  main_buffer->buffer.cursor_row = row - 1;
  main_buffer->buffer.cursor_col = 0;

  return true;
}

Provider goto_line_provider = {
  .get_opts = get_opts,
  .free_opts = free_opts,
  .execute = execute,
};
