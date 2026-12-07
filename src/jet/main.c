#include <wchar.h>

#include "shl/shl-defs.h"
#include "shl/shl-log.h"
#include "viking/viking.h"
#include "winx/event.h"
#include "cns/cns.h"
#include "../../build/assets.c"
#include "text-renderer.h"
#include "shape-renderer.h"
#include "editor.h"
#include "buffer.h"
#include "provider.h"
#include "searcher.h"
#include "platform.h"
// Customize your editor here!
#include "config.h"
#define STB_TRUETYPE_IMPLEMENTATION
#include "stb_truetype.h"
#define SHL_STR_IMPLEMENTATION
#include "shl/shl-str.h"

#define ASTR(name) ((Str) { (char *) name, name##_len })

#define CURRENT_MAIN_BUFFER()                                 \
  editor.main_buffers.items[editor.current_main_buffer_index]

#define CURRENT_BUFFER()                                             \
  editor.main_buffers.items[editor.current_main_buffer_index].buffer

#define CURRENT_SCROLL()                                             \
  editor.main_buffers.items[editor.current_main_buffer_index].scroll

#define CURRENT_FILE_PATH()                                             \
  editor.main_buffers.items[editor.current_main_buffer_index].file_path

#define CURRENT_ABS_FILE_PATH()                                             \
  editor.main_buffers.items[editor.current_main_buffer_index].abs_file_path

#define CURRENT_ERRORS()                                             \
  editor.main_buffers.items[editor.current_main_buffer_index].errors

#define CURRENT_WARNINGS()                                             \
  editor.main_buffers.items[editor.current_main_buffer_index].warnings

#define CURRENT_INFOS()                                             \
  editor.main_buffers.items[editor.current_main_buffer_index].infos

#define CURRENT_HIGHLIGHTER()                                             \
  editor.main_buffers.items[editor.current_main_buffer_index].highlighter

static u32 get_max_visual_line_len(WideStr line, WinxWindow *window, TextRenderer *tr, f32 x_offset) {
  f32 editor_width = window->width - BUFFER_PADDING * 2.0 - x_offset;
  f32 line_width = tr_measure_text(tr, line.ptr, line.len);
  u32 space = U' ';
  f32 space_width = tr_measure_text(tr, &space, 1);
  u32 spaces = 0;
  while (line_width + spaces * space_width < editor_width)
    ++spaces;
  while (line.len > 0 &&
         tr_measure_text(tr, line.ptr, line.len) + spaces * space_width > editor_width)
    --line.len;
  return line.len + spaces;
}

static void get_buffer_selection_bounds(Buffer *buffer,
                                        u32 *min_row, u32 *min_col,
                                        u32 *max_row, u32 *max_col) {
  if (buffer->is_selecting) {
    if (buffer->cursor_row > buffer->anchor_row ||
        (buffer->cursor_row == buffer->anchor_row &&
         buffer->cursor_col >= buffer->anchor_col)) {
      *min_row = buffer->anchor_row;
      *min_col = buffer->anchor_col;
      *max_row = buffer->cursor_row;
      *max_col = buffer->cursor_col;
    } else {
      *min_row = buffer->cursor_row;
      *min_col = buffer->cursor_col;
      *max_row = buffer->anchor_row;
      *max_col = buffer->anchor_col;
    }
  } else {
    *min_row = buffer->cursor_row;
    *min_col = buffer->cursor_col;
    *max_row = buffer->cursor_row;
    *max_col = buffer->cursor_col + 1;
  }
}

static void handle_selection_deletion(Editor *editor, MainBuffer *main_buffer) {
  Buffer *buffer = &main_buffer->buffer;
  if (!buffer->is_selecting)
    return;

  if (buffer->cursor_row > buffer->anchor_row) {
    u32 sel_height = buffer->cursor_row - buffer->anchor_row;
    u32 prev_row = buffer->cursor_row;
    for (u32 i = 0; i < sel_height; ++i) {
      editor_update_inline_errors_before_action(editor, ActionRemoveLineBeforeCursor);
      editor_update_completions_before_action(editor, ActionRemoveLineBeforeCursor);
      highlighter_update_before_action(main_buffer, ActionRemoveLineBeforeCursor);
      --buffer->cursor_row;
    }
    buffer->cursor_row = prev_row;
  } else if (buffer->anchor_row > buffer->cursor_row) {
    u32 sel_height = buffer->anchor_row - buffer->cursor_row;
    for (u32 i = 0; i < sel_height; ++i) {
      editor_update_inline_errors_before_action(editor, ActionRemoveLineAtCursor);
      editor_update_completions_before_action(editor, ActionRemoveLineAtCursor);
      highlighter_update_before_action(main_buffer, ActionRemoveLineAtCursor);
    }
  }
}

static CnsResult connected(CnsCtx *ctx, CnsConnection *connection) {
  Editor *editor = cns_get_user_data(ctx);
  editor->jwrap = connection;

  return CnsResultOk;
}

static CnsResult data(CnsCtx *ctx, CnsConnection *connection, unsigned char *data, unsigned long data_len) {
  (void) ctx;
  (void) connection;

  if (data_len < sizeof(u32))
    return CnsResultOk;

  u32 entries_len = *(u32 *) data;
  data += sizeof(u32);
  data_len -= sizeof(u32);

  Editor *editor = cns_get_user_data(ctx);

  u32 len = data_len;
  Message message;
  for (u32 i = 0; i < entries_len; ++i) {
    if (!decode_message(&message, &data, &len))
      break;
    if (message.kind == MessageKindRerun) {
      editor_clear_entries(editor);
      editor->entry_cursor = (u32) -1;
    } else if (message.kind == MessageKindEntry) {
      switch (message.as.entry.kind) {
      case EntryKindError: DA_APPEND(editor->errors,   message.as.entry); break;
      case EntryKindWarn:  DA_APPEND(editor->warnings, message.as.entry); break;
      case EntryKindInfo:  DA_APPEND(editor->infos,    message.as.entry); break;
      }
    }
  }

  for (u32 i = 0; i < editor->main_buffers.len; ++i)
    main_buffer_rebuild_entries(editor->main_buffers.items + i, editor);

  return CnsResultOk;
}

static void disconnected(CnsCtx *ctx, CnsConnection *connection) {
  Editor *editor = cns_get_user_data(ctx);
  if (editor->jwrap == connection)
    editor->jwrap = NULL;
}

i32 main(i32 argc, char **argv) {
  Winx *winx = winx_init();
  WinxWindow *window = winx_init_window(winx, STR_LIT("Jet"),
                                        1600, 900,
                                        WinxGraphicsModeVulkan,
                                        NULL);
  window->target_fps = winx_get_refresh_rate(window);

  VikInstance *instance = vik_make_instance(window, VikRequestFlagsNone, false);
  VikExecutor *executor = vik_make_executor(instance);

  Atlas atlas = atlas_make(instance, ASTR(fonts_JetBrainsMono_Medium_ttf));

  TextRenderer tr = tr_make(window, instance, executor,
                            &atlas,
                            ASTR(build_shaders_text_vert_spv),
                            ASTR(build_shaders_text_frag_spv),
                            ASTR(build_shaders_sel_vert_spv),
                            ASTR(build_shaders_sel_frag_spv));
  tr_resize(&tr, window->width, window->height);

  TextRenderer str = tr_make(window, instance, executor,
                             &atlas,
                             ASTR(build_shaders_text_vert_spv),
                             ASTR(build_shaders_text_frag_spv),
                             ASTR(build_shaders_sel_vert_spv),
                             ASTR(build_shaders_sel_frag_spv));
  tr_resize(&str, window->width, window->height);

  TextRenderer ptr = tr_make(window, instance, executor,
                             &atlas,
                             ASTR(build_shaders_text_vert_spv),
                             ASTR(build_shaders_text_frag_spv),
                             ASTR(build_shaders_sel_vert_spv),
                             ASTR(build_shaders_sel_frag_spv));
  tr_resize(&ptr, window->width, window->height);

  ShapeRenderer sr = sr_make(instance, executor,
                            ASTR(build_shaders_shape_vert_spv),
                            ASTR(build_shaders_shape_frag_spv),
                            ASTR(build_shaders_circle_vert_spv),
                            ASTR(build_shaders_circle_frag_spv));
  sr_resize(&sr, window->width, window->height);

  Editor editor = {0};

  editor.palette_buffer = buffer_make();
  editor.search_buffer = buffer_make();
  editor.mode = JetModeEditor;
  editor.font_scale = DEFAULT_FONT_SCALE;

  if (argc > 1) {
    Str cwd = get_current_dir();

    for (u32 i = 1; i < (u32) argc; ++i) {
      MainBuffer main_buffer = main_buffer_make(NULL);
      buffer_read_file(&main_buffer.buffer, argv[i]);
      main_buffer.file_path = strdup(argv[i]);

      StringBuilder sb = {0};
      sb_push_str(&sb, cwd);
      sb_push_char(&sb, '/');
      sb_push(&sb, argv[i]);
      main_buffer.abs_file_path = sb_to_str(sb);

      highlighter_do_main_buffer(&main_buffer);

      DA_APPEND(editor.main_buffers, main_buffer);
      editor_build_completions(&editor, editor.main_buffers.len - 1);
      editor_switch_main_buffer(&editor, editor.main_buffers.len - 1);
    }

    free(cwd.ptr);
  } else {
    MainBuffer main_buffer = main_buffer_make(NULL);
    DA_APPEND(editor.main_buffers, main_buffer);
    editor_build_completions(&editor, editor.main_buffers.len - 1);
  }

  bool is_running = true;
  bool is_shift_pressed = false;
  bool is_ctrl_pressed = false;
  bool is_alt_pressed = false;

  tr_set_bg_color(&tr, BG_COLOR);
  tr_set_fg_color(&tr, FG_COLOR);
  tr_set_sel_color(&tr, ACC_COLOR);

  tr_set_sel_color(&ptr, ACC_COLOR);

  // Network initialization for jwrap integration
  CnsCtx *cns = cns_create();
  cns_set_user_data(cns, &editor);

  char socket_path[512];
  snprintf(socket_path, sizeof(socket_path), "%s%u",
           get_socket_path_prefix(), get_process_id());

  CnsListenInfo listen_info = {
    .proto = CnsProtoUnix,
    .receive_timeout = 1,
    .connected_cb = connected,
    .data_cb = data,
    .disconnected_cb = disconnected,
  };
  CnsError cns_error = cns_unix_listen(cns, socket_path, &listen_info);
  bool is_server_active = cns_error == CnsErrorOk;
  if (!is_server_active)
    WARN("Failed to create server: %s\n", cns_get_error_str(cns_error));

  while (is_running) {
    WinxEvent event;
    while ((event = winx_get_event(window, false)).kind != WinxEventKindNone) {
      is_running &= event.kind != WinxEventKindQuit;
      if (!is_running)
        break;

      switch (event.kind) {
      case WinxEventKindResize: {
        tr_resize(&tr, event.as.resize.width, event.as.resize.height);
        tr_resize(&str, event.as.resize.width, event.as.resize.height);
        tr_resize(&ptr, event.as.resize.width, event.as.resize.height);
        sr_resize(&sr, event.as.resize.width, event.as.resize.height);
      } break;

      case WinxEventKindKeyPress:
      case WinxEventKindKeyHold: {
        switch (event.as.key.key_code) {
        case WinxKeyCodeLeftShift: {
          is_shift_pressed = true;
        } break;

        case WinxKeyCodeLeftControl: {
          is_ctrl_pressed = true;
        } break;

        case WinxKeyCodeLeftAlt: {
          is_alt_pressed = true;
        } break;

        case WinxKeyCodeEnter: {
          if (!is_ctrl_pressed) {
            if (editor.mode == JetModeEditor) {
              WideStr word = buffer_get_word_at_cursor(&CURRENT_BUFFER());
              if (editor.completing &&
                  editor.completions_scroll < editor.actual_completions.len &&
                  word.len >= MINIMAL_COMPLETION_PREFIX_LENGTH) {
                WideStr line = buffer_get_current_line(&CURRENT_BUFFER());
                Completion *completion =
                  editor.actual_completions.items + editor.completions_scroll;
                while (CURRENT_BUFFER().cursor_col < line.len &&
                       is_part_of_word(line.ptr[CURRENT_BUFFER().cursor_col]))
                  ++CURRENT_BUFFER().cursor_col;

                for (u32 i = 0; i < word.len; ++i) {
                  editor_update_inline_errors_before_action(&editor, ActionRemoveBeforeCursor);
                  editor_update_completions_before_action(&editor, ActionRemoveBeforeCursor);
                  highlighter_update_before_action(&CURRENT_MAIN_BUFFER(), ActionRemoveBeforeCursor);

                  buffer_remove_before_cursor(&CURRENT_BUFFER());
                }

                for (u32 i = 0; i < completion->wsb.len; ++i) {
                  editor_update_inline_errors_before_action(&editor, ActionInsert);
                  editor_update_completions_before_action(&editor, ActionInsert);
                  highlighter_update_before_action(&CURRENT_MAIN_BUFFER(), ActionInsert);

                  buffer_insert(&CURRENT_BUFFER(), completion->wsb.items[i]);
                }

                highlighter_redo_line(&CURRENT_MAIN_BUFFER(), CURRENT_BUFFER().cursor_row);

                editor.completing = false;
              } else {
                editor_update_inline_errors_before_action(&editor, ActionInsertLine);
                editor_update_completions_before_action(&editor, ActionInsertLine);
                highlighter_update_before_action(&CURRENT_MAIN_BUFFER(), ActionInsertLine);

                buffer_insert_new_line(&CURRENT_BUFFER());

                highlighter_redo_line(&CURRENT_MAIN_BUFFER(), CURRENT_BUFFER().cursor_row - 1);
              }
            } else if (editor.mode == JetModeCommandPalette) {
              if (editor.selected_option < editor.options.len) {
                if (editor.provider->execute(&editor, editor.options, editor.selected_option)) {
                  editor.mode = JetModeEditor;
                  editor.provider->free_opts(editor.options);
                  editor.options = (PaletteOptions) {0};
                }
                buffer_reset(&editor.palette_buffer);
              }
            } else if (editor.mode == JetModeSearch) {
              searcher_delete(&editor.searcher);
              editor.mode = JetModeEditor;
            }
          }
        } break;

        case WinxKeyCodeTab: {
          if (!is_ctrl_pressed) {
            if (editor.mode == JetModeEditor) {
              if (editor.completing &&
                  buffer_get_word_at_cursor(&CURRENT_BUFFER()).len >+ MINIMAL_COMPLETION_PREFIX_LENGTH &&
                  editor.actual_completions.len > 0 &&
                  editor.completions_scroll < editor.actual_completions.len) {
                if (is_shift_pressed) {
                  if (editor.completions_scroll > 0)
                    --editor.completions_scroll;
                  else if (editor.actual_completions.len == 0)
                    editor.completions_scroll = 0;
                  else
                    editor.completions_scroll = editor.actual_completions.len - 1;
                } else {
                  if (editor.completions_scroll + 1 < editor.actual_completions.len)
                    ++editor.completions_scroll;
                  else
                    editor.completions_scroll = 0;
                }
              } else {
                if (is_shift_pressed) {
                  u32 min_row, min_col, max_row, max_col;
                  get_buffer_selection_bounds(&CURRENT_BUFFER(),
                                              &min_row, &min_col,
                                              &max_row, &max_col);

                  u32 prev_col = CURRENT_BUFFER().cursor_col;
                  CURRENT_BUFFER().cursor_col = 0;

                  Buffer *buffer = editor_current_buffer(&editor);
                  u32 diff = 0;

                  if (CURRENT_BUFFER().is_selecting) {
                    u32 prev_row = CURRENT_BUFFER().cursor_row;

                    CURRENT_BUFFER().is_selecting = false;

                    for (u32 i = min_row; i <= max_row; ++i) {
                      CURRENT_BUFFER().cursor_row = i;

                      for (u32 j = 0;
                           j < SPACES_PER_TAB &&
                           buffer_get_char_at_cursor(buffer) == ' ';
                           ++j) {
                        editor_update_inline_errors_before_action(&editor, ActionRemoveAtCursor);
                        editor_update_completions_before_action(&editor, ActionRemoveAtCursor);
                        highlighter_update_before_action(&CURRENT_MAIN_BUFFER(), ActionRemoveAtCursor);

                        buffer_remove_at_cursor(buffer);

                        if (i == prev_row)
                          ++diff;
                      }

                      editor_update_completions_after_action(&editor, ActionRemoveAtCursor);
                      highlighter_redo_line(&CURRENT_MAIN_BUFFER(), CURRENT_BUFFER().cursor_row);
                    }

                    CURRENT_BUFFER().is_selecting = true;
                    CURRENT_BUFFER().cursor_row = prev_row;
                  } else {
                    for (u32 i = 0;
                         i < SPACES_PER_TAB &&
                         buffer_get_char_at_cursor(buffer) == ' ';
                         ++i) {
                      editor_update_inline_errors_before_action(&editor, ActionRemoveAtCursor);
                      editor_update_completions_before_action(&editor, ActionRemoveAtCursor);
                      highlighter_update_before_action(&CURRENT_MAIN_BUFFER(), ActionRemoveAtCursor);

                      buffer_remove_at_cursor(buffer);

                        ++diff;
                    }

                    editor_update_completions_after_action(&editor, ActionRemoveAtCursor);
                    highlighter_redo_line(&CURRENT_MAIN_BUFFER(), CURRENT_BUFFER().cursor_row);
                  }

                  CURRENT_BUFFER().cursor_col = prev_col < diff ? 0 : prev_col - diff;
                } else {
                  u32 min_row, min_col, max_row, max_col;
                  get_buffer_selection_bounds(&CURRENT_BUFFER(),
                                              &min_row, &min_col,
                                              &max_row, &max_col);

                  u32 prev_col = CURRENT_BUFFER().cursor_col;
                  CURRENT_BUFFER().cursor_col = 0;

                  if (CURRENT_BUFFER().is_selecting) {
                    u32 prev_row = CURRENT_BUFFER().cursor_row;

                    CURRENT_BUFFER().is_selecting = false;

                    for (u32 i = min_row; i <= max_row; ++i) {
                      CURRENT_BUFFER().cursor_row = i;
                      CURRENT_BUFFER().cursor_col = 0;

                      for (u32 j = 0; j < SPACES_PER_TAB; ++j) {
                        editor_update_inline_errors_before_action(&editor, ActionInsert);
                        editor_update_completions_before_action(&editor, ActionInsert);
                        highlighter_update_before_action(&CURRENT_MAIN_BUFFER(), ActionInsert);

                        buffer_insert(editor_current_buffer(&editor), ' ');
                      }

                      editor_update_completions_after_action(&editor, ActionInsert);
                      highlighter_redo_line(&CURRENT_MAIN_BUFFER(), CURRENT_BUFFER().cursor_row);
                    }

                    CURRENT_BUFFER().is_selecting = true;
                    CURRENT_BUFFER().cursor_row = prev_row;
                  } else {
                    for (u32 i = 0; i < SPACES_PER_TAB; ++i) {
                      editor_update_inline_errors_before_action(&editor, ActionInsert);
                      editor_update_completions_before_action(&editor, ActionInsert);
                      highlighter_update_before_action(&CURRENT_MAIN_BUFFER(), ActionInsert);

                      buffer_insert(editor_current_buffer(&editor), ' ');
                    }

                    editor_update_completions_after_action(&editor, ActionInsert);
                    highlighter_redo_line(&CURRENT_MAIN_BUFFER(), CURRENT_BUFFER().cursor_row);
                  }

                  CURRENT_BUFFER().cursor_col = prev_col + SPACES_PER_TAB;
                }
              }
            } else if (editor.mode == JetModeCommandPalette) {
              if (editor.selected_option < editor.options.len) {
                buffer_reset(editor_current_buffer(&editor));
                PaletteOption *option = editor.options.items + editor.selected_option;
                for (u32 i = 0; i < option->name.len; ++i)
                  buffer_insert(editor_current_buffer(&editor), option->name.ptr[i]);
                editor.selected_option = 0;
              }
            }
          }
        } break;

        case WinxKeyCodeBackspace: {
          if (editor.mode == JetModeSearch) {
            searcher_undo(&editor.searcher,
                          &CURRENT_BUFFER().cursor_row,
                          &CURRENT_BUFFER().cursor_col,
                          &editor.search_buffer);
          } else {
            if (editor.mode == JetModeEditor) {
              handle_selection_deletion(&editor, &CURRENT_MAIN_BUFFER());

              if (CURRENT_BUFFER().cursor_col == 0) {
                editor_update_inline_errors_before_action(&editor, ActionRemoveLineBeforeCursor);
                editor_update_completions_before_action(&editor, ActionRemoveLineBeforeCursor);
                highlighter_update_before_action(&CURRENT_MAIN_BUFFER(), ActionRemoveLineBeforeCursor);
              } else {
                editor_update_inline_errors_before_action(&editor, ActionRemoveBeforeCursor);
                editor_update_completions_before_action(&editor, ActionRemoveBeforeCursor);
              }
            }

            if (is_ctrl_pressed)
              buffer_remove_word_before_cursor(editor_current_buffer(&editor));
            else
              buffer_remove_before_cursor(editor_current_buffer(&editor));

            if (editor.mode == JetModeEditor) {
              editor_update_completions_after_action(&editor, ActionInsert);
              highlighter_redo_line(&CURRENT_MAIN_BUFFER(), CURRENT_BUFFER().cursor_row);
            }
          }
        } break;

        case WinxKeyCodeDelete: {
          if (editor.mode == JetModeEditor) {
            handle_selection_deletion(&editor, &CURRENT_MAIN_BUFFER());

            WideStr line = buffer_get_current_line(&CURRENT_BUFFER());
            if (CURRENT_BUFFER().cursor_col == line.len) {
              editor_update_inline_errors_before_action(&editor, ActionRemoveLineAtCursor);
              highlighter_update_before_action(&CURRENT_MAIN_BUFFER(), ActionRemoveLineAtCursor);
            } else {
              editor_update_inline_errors_before_action(&editor, ActionRemoveAtCursor);
              editor_update_completions_before_action(&editor, ActionRemoveAtCursor);
            }
          }

          if (is_ctrl_pressed)
            buffer_remove_word_at_cursor(editor_current_buffer(&editor));
          else
            buffer_remove_at_cursor(editor_current_buffer(&editor));

          if (editor.mode == JetModeEditor) {
            editor_update_completions_after_action(&editor, ActionInsert);
            highlighter_redo_line(&CURRENT_MAIN_BUFFER(), CURRENT_BUFFER().cursor_row);
          }
        } break;

        case WinxKeyCodeLeft: {
          if (is_ctrl_pressed) {
            if (is_alt_pressed) {
              if (editor.mode == JetModeEditor) {
                if (editor.current_main_buffer_index > 0)
                  editor_switch_main_buffer(&editor, editor.current_main_buffer_index - 1);
                else
                  editor_switch_main_buffer(&editor, editor.main_buffers.len - 1);
              }
            } else {
              buffer_move_left_word(editor_current_buffer(&editor), is_shift_pressed);
            }
          } else {
            buffer_move_left(editor_current_buffer(&editor), is_shift_pressed);
          }

          editor.completing = false;
        } break;

        case WinxKeyCodeRight: {
          if (is_ctrl_pressed) {
            if (is_alt_pressed) {
              if (editor.mode == JetModeEditor) {
                if (editor.current_main_buffer_index + 1 < editor.main_buffers.len)
                  editor_switch_main_buffer(&editor, editor.current_main_buffer_index + 1);
                else
                  editor_switch_main_buffer(&editor, 0);
              }
            } else {
              buffer_move_right_word(editor_current_buffer(&editor), is_shift_pressed);
            }
          } else {
            buffer_move_right(editor_current_buffer(&editor), is_shift_pressed);
          }

          editor.completing = false;
        } break;

        case WinxKeyCodeDown: {
          if (editor.mode == JetModeEditor) {
            if (is_ctrl_pressed) {
              if (is_alt_pressed) {
                u32 len = editor.errors.len + editor.warnings.len + editor.infos.len;
                if (editor.entry_cursor == (u32) -1) {
                  if (len > 0) {
                    editor.entry_cursor = 0;
                    if (editor.entry_cursor < len)
                      editor_go_to_entry(&editor, editor_get_entry(&editor, editor.entry_cursor));
                  }
                } else if (editor.entry_cursor + 1 < len) {
                  ++editor.entry_cursor;
                  editor_go_to_entry(&editor, editor_get_entry(&editor, editor.entry_cursor));
                }
              } else {
                buffer_move_down_paragraph(editor_current_buffer(&editor), is_shift_pressed);
              }
            } else {
              if (editor.completing &&
                  buffer_get_word_at_cursor(&CURRENT_BUFFER()).len >+ MINIMAL_COMPLETION_PREFIX_LENGTH &&
                  editor.actual_completions.len > 0 &&
                  editor.completions_scroll < editor.actual_completions.len) {
                if (editor.completions_scroll + 1 < editor.actual_completions.len)
                  ++editor.completions_scroll;
                else
                  editor.completions_scroll = 0;
              } else {
                WideStr line = buffer_get_current_line(&CURRENT_BUFFER());
                u32 max_visual_line_len =
                  get_max_visual_line_len(line, window, &tr, editor.x_offset);
                buffer_move_down(editor_current_buffer(&editor),
                                 is_shift_pressed,
                                 max_visual_line_len);

                editor.completing = false;
              }
            }
          } else if (editor.mode == JetModeCommandPalette) {
            if (editor.selected_option + 1 < editor.options.len)
              ++editor.selected_option;
            else
              editor.selected_option = 0;
          }
        } break;

        case WinxKeyCodeUp: {
          if (editor.mode == JetModeEditor) {
            if (is_ctrl_pressed) {
              if (is_alt_pressed) {
                u32 len = editor.errors.len + editor.warnings.len + editor.infos.len;
                if (len > 0) {
                  if (editor.entry_cursor == (u32) -1) {
                    editor.entry_cursor = len - 1;
                    editor_go_to_entry(&editor, editor_get_entry(&editor, editor.entry_cursor));
                  } else if (editor.entry_cursor > 0) {
                    --editor.entry_cursor;
                    editor_go_to_entry(&editor, editor_get_entry(&editor, editor.entry_cursor));
                  }
                }
              } else {
                buffer_move_up_paragraph(editor_current_buffer(&editor), is_shift_pressed);
              }
            } else {
              if (editor.completing &&
                  buffer_get_word_at_cursor(&CURRENT_BUFFER()).len >+ MINIMAL_COMPLETION_PREFIX_LENGTH &&
                  editor.actual_completions.len > 0 &&
                  editor.completions_scroll < editor.actual_completions.len) {
                if (editor.completions_scroll > 0)
                  --editor.completions_scroll;
                else if (editor.actual_completions.len == 0)
                  editor.completions_scroll = 0;
                else
                  editor.completions_scroll = editor.actual_completions.len - 1;
              } else {
                WideStr line = buffer_get_current_line(&CURRENT_BUFFER());
                u32 max_visual_line_len =
                  get_max_visual_line_len(line, window, &tr, editor.x_offset);
                buffer_move_up(editor_current_buffer(&editor),
                               is_shift_pressed,
                               max_visual_line_len);

                editor.completing = false;
              }
            }
          } else if (editor.mode == JetModeCommandPalette) {
            if (editor.selected_option > 0)
              --editor.selected_option;
            else if (editor.options.len > 0)
              editor.selected_option = editor.options.len - 1;
          }
        } break;

        case WinxKeyCodeEqual: {
          if (is_ctrl_pressed && editor.font_scale < MAX_FONT_SCALE)
            ++editor.font_scale;
        } break;

        case WinxKeyCodeMinus: {
          if (is_ctrl_pressed && editor.font_scale > MIN_FONT_SCALE)
            --editor.font_scale;
        } break;

        case WinxKeyCodeP: {
          if (is_ctrl_pressed) {
            if (editor.mode == JetModeEditor) {
              editor.provider = &command_provider;
              editor.selected_option = 0;
              editor.mode = JetModeCommandPalette;
              editor.completing = false;
              buffer_reset(editor_current_buffer(&editor));
            } else if (editor.mode == JetModeCommandPalette) {
              editor.mode = JetModeEditor;
              editor.provider->free_opts(editor.options);
              editor.options = (PaletteOptions) {0};
            }
          }
        } break;

        case WinxKeyCodeA: {
          if (is_ctrl_pressed)
            buffer_goto_line_begin(editor_current_buffer(&editor), is_shift_pressed);
          else if (is_alt_pressed)
            buffer_goto_buffer_begin(editor_current_buffer(&editor), is_shift_pressed);
        } break;

        case WinxKeyCodeE: {
          if (is_ctrl_pressed)
            buffer_goto_line_end(editor_current_buffer(&editor), is_shift_pressed);
          else if (is_alt_pressed)
            buffer_goto_buffer_end(editor_current_buffer(&editor), is_shift_pressed);
        } break;

        case WinxKeyCodeW: {
          if (is_ctrl_pressed) {
            if (editor.mode == JetModeEditor) {
              editor.provider = &error_provider;
              editor.selected_option = editor.entry_cursor;
              editor.mode = JetModeCommandPalette;
              editor.completing = false;
              buffer_reset(editor_current_buffer(&editor));
            } else if (editor.mode == JetModeCommandPalette) {
              editor.mode = JetModeEditor;
              editor.provider->free_opts(editor.options);
              editor.options = (PaletteOptions) {0};
            }
          }
        } break;

        case WinxKeyCodeO: {
          if (is_ctrl_pressed && editor.mode == JetModeEditor) {
            editor.provider = &open_file_provider;
            editor.selected_option = 0;
            editor.mode = JetModeCommandPalette;
            editor.completing = false;
            buffer_reset(editor_current_buffer(&editor));
          }
        } break;

        case WinxKeyCodeS: {
          if (is_ctrl_pressed && editor.mode == JetModeEditor && CURRENT_BUFFER().is_dirty) {
            if (is_shift_pressed || !CURRENT_FILE_PATH()) {
              editor.provider = &save_file_provider;
              editor.selected_option = 0;
              editor.mode = JetModeCommandPalette;
              editor.completing = false;
              buffer_reset(editor_current_buffer(&editor));
            } else {
              Str abs_file_path = CURRENT_ABS_FILE_PATH();
              char *abs_file_path_cstr = malloc(abs_file_path.len + 1);
              memcpy(abs_file_path_cstr, abs_file_path.ptr, abs_file_path.len);
              abs_file_path_cstr[abs_file_path.len] = '\0';
              buffer_write_file(editor_current_buffer(&editor), abs_file_path_cstr);
              free(abs_file_path_cstr);

              if (editor.jwrap) {
                ByteBuffer buffer = {0};
                Message message = { MessageKindRerun, {} };
                encode_message(&buffer, &message);
                cns_unix_send(editor.jwrap, buffer.items, buffer.len);
                free(buffer.items);
              }
            }
          }
        } break;

        case WinxKeyCodeN: {
          if (is_ctrl_pressed && editor.mode == JetModeEditor) {
            MainBuffer main_buffer = main_buffer_make(NULL);
            DA_APPEND(editor.main_buffers, main_buffer);
            editor_build_completions(&editor, editor.main_buffers.len - 1);
            editor_switch_main_buffer(&editor, editor.main_buffers.len - 1);
          }
        } break;

        case WinxKeyCodeQ: {
          if (is_ctrl_pressed)
            is_running = false;
        } break;

        case WinxKeyCodeK: {
          if (is_ctrl_pressed) {
            for (u32 i = 0; i < CURRENT_MAIN_BUFFER().completion_lines.len; ++i) {
              Completions *completions = CURRENT_MAIN_BUFFER().completion_lines.items + i;
              for (u32 j = 0; j < completions->len; ++j)
                free(completions->items[j].wsb.items);
            }
            if (CURRENT_MAIN_BUFFER().completion_lines.items)
              free(CURRENT_MAIN_BUFFER().completion_lines.items);
            buffer_delete(&CURRENT_BUFFER());
            if (CURRENT_FILE_PATH())
              free(CURRENT_FILE_PATH());
            if (CURRENT_ABS_FILE_PATH().ptr)
              free(CURRENT_ABS_FILE_PATH().ptr);
            if (CURRENT_ERRORS().items)
              free(CURRENT_ERRORS().items);
            if (CURRENT_WARNINGS().items)
              free(CURRENT_WARNINGS().items);
            if (CURRENT_INFOS().items)
              free(CURRENT_INFOS().items);
            highlighter_delete(&CURRENT_HIGHLIGHTER());
            DA_REMOVE_AT(editor.main_buffers, editor.current_main_buffer_index);
            if (editor.main_buffers.len == 0) {
              MainBuffer main_buffer = main_buffer_make(NULL);
              DA_APPEND(editor.main_buffers, main_buffer);
            }
            if (editor.current_main_buffer_index > 0)
              editor_switch_main_buffer(&editor, editor.current_main_buffer_index - 1);
          }
        } break;

        case WinxKeyCodeF: {
          if (is_ctrl_pressed) {
            if (editor.mode == JetModeEditor) {
              editor.mode = JetModeSearch;
              editor.is_searching_backwards = is_shift_pressed;
              searcher_init(&editor.searcher, &CURRENT_BUFFER());
              buffer_reset(&editor.search_buffer);
            } else if (editor.mode == JetModeSearch) {
              if (is_shift_pressed) {
                searcher_prev_match(&editor.searcher,
                                    &CURRENT_BUFFER().cursor_row,
                                    &CURRENT_BUFFER().cursor_col,
                                    true);
              } else {
                searcher_next_match(&editor.searcher,
                                    &CURRENT_BUFFER().cursor_row,
                                    &CURRENT_BUFFER().cursor_col,
                                    true);
              }
            }
          }
        } break;

        case WinxKeyCodeZ: {
          if (is_ctrl_pressed) {
            if (is_shift_pressed) {
              Buffer *buffer = editor_current_buffer(&editor);
              u32 prev_row;

              if (buffer->redos.len > 0) {
                BufferAction *action = buffer->redos.items + buffer->redos.len - 1;
                editor_update_before_buffer_action(&editor, action, true);

                prev_row = buffer->redos.items[buffer->redos.len - 1].cursor_row;
              }

              buffer_redo(buffer);

              if (buffer->redos.len > 0 && editor.mode == JetModeEditor)
                for (u32 i = prev_row; i < CURRENT_BUFFER().cursor_row; ++i)
                  highlighter_redo_line(&CURRENT_MAIN_BUFFER(), i);
            } else {
              Buffer *buffer = editor_current_buffer(&editor);
              u32 prev_row;

              if (buffer->undos.len > 0) {
                BufferAction *action = buffer->undos.items + buffer->undos.len - 1;
                editor_update_before_buffer_action(&editor, action, false);

                prev_row = buffer->undos.items[buffer->undos.len - 1].cursor_row;
              }

              buffer_undo(buffer);

              if (editor.mode == JetModeEditor)
                for (u32 i = prev_row; i < CURRENT_BUFFER().cursor_row; ++i)
                  highlighter_redo_line(&CURRENT_MAIN_BUFFER(), i);
            }
          }
        } break;

        case WinxKeyCodeC: {
          if (is_ctrl_pressed) {
            Buffer *buffer = editor_current_buffer(&editor);
            Str selection = buffer_get_selection_str(buffer);
            if (selection.len > 0) {
              winx_set_clipboard_content(window, selection.ptr, selection.len);
              free(selection.ptr);
            }
          }
        } break;

        case WinxKeyCodeV: {
          if (is_ctrl_pressed)
            winx_get_clipboard_content(window);
        } break;

        case WinxKeyCodeX: {
          if (is_ctrl_pressed) {
            Buffer *buffer = editor_current_buffer(&editor);
            Str selection = buffer_get_selection_str(buffer);
            if (selection.len > 0) {
              winx_set_clipboard_content(window, selection.ptr, selection.len);

              if (editor.mode == JetModeEditor) {
                u32 prev_row = CURRENT_BUFFER().cursor_row;
                u32 prev_col = CURRENT_BUFFER().cursor_col;

                u32 unused0, unused1;
                get_buffer_selection_bounds(&CURRENT_BUFFER(),
                                            &CURRENT_BUFFER().cursor_row,
                                            &CURRENT_BUFFER().cursor_col,
                                            &unused0, &unused1);

                for (u32 i = 0; i < selection.len; ++i) {
                  if (selection.ptr[i] == '\n') {
                    editor_update_inline_errors_before_action(&editor, ActionRemoveLineAtCursor);
                    editor_update_completions_before_action(&editor, ActionRemoveLineAtCursor);
                    highlighter_update_before_action(&CURRENT_MAIN_BUFFER(), ActionRemoveLineAtCursor);
                  } else {
                    editor_update_inline_errors_before_action(&editor, ActionRemoveAtCursor);
                    editor_update_completions_before_action(&editor, ActionRemoveAtCursor);
                    highlighter_update_before_action(&CURRENT_MAIN_BUFFER(), ActionRemoveAtCursor);
                  }
                }

                CURRENT_BUFFER().cursor_row = prev_row;
                CURRENT_BUFFER().cursor_col = prev_col;
              }

              free(selection.ptr);

              buffer_remove_before_cursor(buffer);

              if (editor.mode == JetModeEditor)
                highlighter_redo_line(&CURRENT_MAIN_BUFFER(), CURRENT_BUFFER().cursor_row);
            }
          }
        } break;

        case WinxKeyCodeG: {
          if (is_ctrl_pressed) {
            if (editor.mode == JetModeEditor) {
              editor.provider = &goto_line_provider;
              editor.selected_option = 0;
              editor.mode = JetModeCommandPalette;
              editor.completing = false;
              buffer_reset(editor_current_buffer(&editor));
            } else if (editor.mode == JetModeCommandPalette) {
              editor.mode = JetModeEditor;
              editor.provider->free_opts(editor.options);
              editor.options = (PaletteOptions) {0};
            }
          }
        } break;

        case WinxKeyCodeEscape: {
          if (editor.mode == JetModeEditor) {
            editor.completing = false;
          } else if (editor.mode == JetModeCommandPalette) {
            editor.mode = JetModeEditor;
            editor_switch_main_buffer(&editor, editor.current_main_buffer_index);
            editor.provider->free_opts(editor.options);
            editor.options = (PaletteOptions) {0};
          } else if (editor.mode == JetModeSearch) {
            bool iterated = false;
            while (searcher_undo(&editor.searcher,
                                 &CURRENT_BUFFER().cursor_row,
                                 &CURRENT_BUFFER().cursor_col,
                                 &editor.search_buffer))
              iterated = true;
            if (iterated && CURRENT_BUFFER().cursor_col > 0)
              ++CURRENT_BUFFER().cursor_col;
            searcher_delete(&editor.searcher);
            editor.mode = JetModeEditor;
          }
        } break;

        case WinxKeyCodeSpace: {
          if (is_ctrl_pressed && editor.mode == JetModeEditor) {
            editor.completing = true;
            editor.completions_scroll = 0;
          }
        } break;

        default: break;
        }
      } break;

      case WinxEventKindKeyRelease: {
        if (event.as.key.key_code == WinxKeyCodeLeftShift)
          is_shift_pressed = false;
        else if (event.as.key.key_code == WinxKeyCodeLeftControl)
          is_ctrl_pressed = false;
        else if (event.as.key.key_code == WinxKeyCodeLeftAlt)
          is_alt_pressed = false;
      } break;

      case WinxEventKindChar: {
        if (!is_ctrl_pressed && !is_alt_pressed) {
          if (editor.mode == JetModeEditor) {
            handle_selection_deletion(&editor, &CURRENT_MAIN_BUFFER());

            editor_update_inline_errors_before_action(&editor, ActionInsert);
            editor_update_completions_before_action(&editor, ActionInsert);
            highlighter_update_before_action(&CURRENT_MAIN_BUFFER(), ActionInsert);
          }

          buffer_insert(editor_current_buffer(&editor), event.as._char._char);

          if (editor.mode == JetModeEditor) {
            editor_update_completions_after_action(&editor, ActionInsert);
            highlighter_redo_line(&CURRENT_MAIN_BUFFER(), CURRENT_BUFFER().cursor_row);
          }
#if AUTOCOMPLETION
          if (editor.mode == JetModeEditor) {
            if (!editor.completing)
              editor.completions_scroll = 0;
            editor.completing = true;
          }
#endif
          if (editor.mode == JetModeSearch) {
            WideStr line = buffer_get_current_line(&editor.search_buffer);
            searcher_update_pattern(&editor.searcher, line);
            if (editor.is_searching_backwards) {
              if (CURRENT_BUFFER().cursor_row + 1 <
                  buffer_get_rows(&CURRENT_BUFFER()))
                ++CURRENT_BUFFER().cursor_row;
              if (!searcher_prev_match(&editor.searcher,
                                       &CURRENT_BUFFER().cursor_row,
                                       &CURRENT_BUFFER().cursor_col,
                                       line.len == 1) &&
                  CURRENT_BUFFER().cursor_row > 0)
                --CURRENT_BUFFER().cursor_row;
            } else {
              if (CURRENT_BUFFER().cursor_col > 0)
                --CURRENT_BUFFER().cursor_col;
              if (!searcher_next_match(&editor.searcher,
                                       &CURRENT_BUFFER().cursor_row,
                                       &CURRENT_BUFFER().cursor_col,
                                       line.len == 1) &&
                  CURRENT_BUFFER().cursor_col > 1)
                ++CURRENT_BUFFER().cursor_col;
            }
          }
        }
      } break;

      case WinxEventKindClipboardData: {
        Buffer *buffer = editor_current_buffer(&editor);
        Str new_selection = {
          event.as.clipboard_data.data,
          event.as.clipboard_data.len,
        };

        u32 prev_cursor_row = CURRENT_BUFFER().cursor_row;

        while (new_selection.len > 0) {
          u32 _char = get_wide_char(&new_selection);
          if (_char == U'\n') {
            if (editor.mode == JetModeEditor) {
              editor_update_inline_errors_before_action(&editor, ActionInsertLine);
              editor_update_completions_before_action(&editor, ActionInsertLine);
              highlighter_update_before_action(&CURRENT_MAIN_BUFFER(), ActionInsertLine);
            }

            if (editor.mode == JetModeEditor)
              highlighter_redo_line(&CURRENT_MAIN_BUFFER(), prev_cursor_row);

            buffer_insert_new_line(buffer);
          } else {
            if (editor.mode == JetModeEditor) {
              editor_update_inline_errors_before_action(&editor, ActionInsert);
              editor_update_completions_before_action(&editor, ActionInsert);
              highlighter_update_before_action(&CURRENT_MAIN_BUFFER(), ActionInsert);
            }

            buffer_insert(buffer, _char);
          }
        }

        free(event.as.clipboard_data.data);

        if (editor.mode == JetModeEditor)
          highlighter_redo_line(&CURRENT_MAIN_BUFFER(), prev_cursor_row);
      } break;

      default: break;
      }
    }

    tr.rangess = CURRENT_HIGHLIGHTER().rangess;

    if (editor.mode != JetModeEditor || CURRENT_BUFFER().is_selecting)
      editor.completing = false;

    if (editor.completing) {
      // Update actual completions
      WideStr word = buffer_get_word_at_cursor(&CURRENT_BUFFER());
      if (word.len >= MINIMAL_COMPLETION_PREFIX_LENGTH) {
        editor.actual_completions.len = 0;
        for (u32 i = 0; i < editor.main_buffers.len; ++i) {
          MainBuffer *main_buffer = editor.main_buffers.items + i;
          for (u32 j = 0; j < main_buffer->completion_lines.len; ++j) {
            Completions *completions = main_buffer->completion_lines.items + j;
            for (u32 k = 0; k < completions->len; ++k) {
              Completion *completion0 = completions->items + k;
              WideStr completion0_wstr = { completion0->wsb.items, completion0->wsb.len };
              if (wide_str_begins_with(completion0_wstr, word) &&
                  completion0_wstr.len > word.len) {
                bool already_exists = false;
                for (u32 l = 0; l < editor.actual_completions.len; ++l) {
                  Completion *completion1 = editor.actual_completions.items + l;
                  if (completion0->hash == completion1->hash) {
                    already_exists = true;
                    break;
                  }
                }
                if (!already_exists)
                  DA_APPEND(editor.actual_completions, *completion0);
              }
            }
          }
        }

        if (editor.completions_scroll >= editor.actual_completions.len)
          editor.completions_scroll = 0;
      }
    }

    cns_step(cns, 1);

    u32 status_font_scale = editor.font_scale > MAX_STATUS_FONT_SCALE ? MAX_STATUS_FONT_SCALE : editor.font_scale;

    if (!vik_begin_frame(executor, BG_COLOR, 1.0)) {
      winx_draw(window);
      continue;
    }
    {
      u32 min_row, min_col, max_row, max_col;
      if (editor.mode == JetModeCommandPalette) {
        get_buffer_selection_bounds(&editor.palette_buffer,
                                    &min_row, &min_col,
                                    &max_row, &max_col);
      } else if (editor.mode == JetModeSearch) {
        get_buffer_selection_bounds(&editor.search_buffer,
                                    &min_row, &min_col,
                                    &max_row, &max_col);
      }
      tr_begin_frame(&ptr, editor.font_scale,
                     min_row, min_col,
                     max_row, max_col);
    }
    sr_begin_frame(&sr);
    tr_begin_frame(&str, status_font_scale, 0, 0, 0, 0);
    {
      u32 min_row, min_col, max_row, max_col;
      get_buffer_selection_bounds(&CURRENT_BUFFER(),
                                  &min_row, &min_col,
                                  &max_row, &max_col);

      if (editor.mode == JetModeSearch &&
          searcher_has_succesful_searches_in_history(&editor.searcher) &&
          editor.search_buffer.cursor_col > 0)
        max_col += editor.search_buffer.cursor_col - 1;

      tr_begin_frame(&tr, editor.font_scale,
                     min_row, min_col,
                     max_row, max_col);
    }

    // Rendering main buffer
    {
      tr_set_bg_color(&tr, BG_COLOR);

      tr.x_lower_limit = 0.0;
      tr.x_higher_limit = window->width;

      if (CURRENT_SCROLL() > CURRENT_BUFFER().cursor_row)
        CURRENT_SCROLL() = CURRENT_BUFFER().cursor_row;

      tr.line_index = CURRENT_SCROLL();

      u32 buffer[64];
      static_assert(sizeof(u32) == sizeof(wchar_t));
      u32 len = swprintf((i32 *) buffer, ARRAY_LEN(buffer), L"%u",
                         editor.max_visible_line_number);

      f32 line_num_width = tr_measure_text(&tr, buffer, len);
      editor.x_offset = line_num_width + BUFFER_PADDING * 2.0;

      u32 space = U' ';
      f32 space_width = tr_measure_text(&tr, &space, 1);

      u32 visible_lines = 0;

      f32 y = BUFFER_PADDING;
      for (u32 i = CURRENT_SCROLL(); i < CURRENT_BUFFER().lines.len; ++i) {
        editor.max_visible_line_number = i + 1;

        tr_set_fg_color(&tr, GREY_COLOR);
        static_assert(sizeof(u32) == sizeof(wchar_t));
        u32 len = swprintf((i32 *) buffer, ARRAY_LEN(buffer), L"%u", i + 1);
        f32 width = tr_measure_text(&tr, buffer, len);
        tr_draw_text(&tr, buffer, len,
                     BUFFER_PADDING * 2.0 +
                     (line_num_width - width) / 2.0,
                     y);

        tr_set_fg_color(&tr, FG_COLOR);
        WideStr line = buffer_get_line(&CURRENT_BUFFER(), i);
        f32 x;
        f32 new_y = tr_draw_line(&tr, line.ptr, line.len,
                                 BUFFER_PADDING * 2.0 + editor.x_offset, y,
                                 window->width - BUFFER_PADDING * 2.0, &x);
        if (new_y >= window->height - (f32) editor.font_scale - BUFFER_PADDING * 3.0)
          break;
        y = new_y;
        ++visible_lines;

        // Inline error reporting
        if (i < CURRENT_ERRORS().len && CURRENT_ERRORS().items[i]) {
          Str *message = &CURRENT_ERRORS().items[i]->message;
          u32 *text = malloc(message->len * sizeof(*text));
          for (u32 j = 0; j < message->len; ++j)
            text[j] = message->ptr[j];
          tr_set_fg_color(&tr, ERROR_COLOR);
          tr_draw_text(&tr, text,
                       message->len, x + space_width * INLINE_ERROR_OFFSET_MULTIPLIER,
                       new_y - (f32) editor.font_scale);
          tr_set_fg_color(&tr, FG_COLOR);
          free(text);
        } else if (i < CURRENT_WARNINGS().len && CURRENT_WARNINGS().items[i]) {
          Str *message = &CURRENT_WARNINGS().items[i]->message;
          u32 *text = malloc(message->len * sizeof(*text));
          for (u32 j = 0; j < message->len; ++j)
            text[j] = message->ptr[j];
          tr_set_fg_color(&tr, WARN_COLOR);
          tr_draw_text(&tr, text,
                       message->len, x + space_width * INLINE_ERROR_OFFSET_MULTIPLIER,
                       new_y - (f32) editor.font_scale);
          tr_set_fg_color(&tr, FG_COLOR);
          free(text);
        } else if (i < CURRENT_INFOS().len && CURRENT_INFOS().items[i]) {
          Str *message = &CURRENT_INFOS().items[i]->message;
          u32 *text = malloc(message->len * sizeof(*text));
          for (u32 j = 0; j < message->len; ++j)
            text[j] = message->ptr[j];
          tr_set_fg_color(&tr, INFO_COLOR);
          tr_draw_text(&tr, text,
                       message->len, x + space_width * INLINE_ERROR_OFFSET_MULTIPLIER,
                       new_y - (f32) editor.font_scale);
          tr_set_fg_color(&tr, FG_COLOR);
          free(text);
        }
      }

      if (CURRENT_SCROLL() + visible_lines < CURRENT_BUFFER().cursor_row + 1)
        CURRENT_SCROLL() = CURRENT_BUFFER().cursor_row - visible_lines + 1;
    }

    if (editor.completing) {
      WideStr word = buffer_get_word_at_cursor(&CURRENT_BUFFER());
      if (word.len >= MINIMAL_COMPLETION_PREFIX_LENGTH) {
        if (editor.actual_completions.len > 0) {
          // Rendering completion options

          f32 x = tr.sel_end_x;
          f32 y = tr.sel_end_y + (f32) editor.font_scale;
          f32 width =
            MAX_COMPLETIONS_WINDOW_WIDTH +
            COMPLETIONS_WINDOW_BORDER_WIDTH * 2.0;
          f32 height =
            (f32) COMPLETIONS_WINDOW_CAPACITY *
            (f32) editor.font_scale +
            BUFFER_PADDING +
              COMPLETIONS_WINDOW_BORDER_WIDTH * 2.0;

          if (x + width > window->width - BUFFER_PADDING)
            x -= x + width - (window->width - BUFFER_PADDING);

          if (y + height >
              window->height - ((f32) editor.font_scale + BUFFER_PADDING))
            y -= height + (f32) editor.font_scale;

          sr_draw_rect(&sr, x, y, width, height, FG_COLOR, 1.0);

          x += COMPLETIONS_WINDOW_BORDER_WIDTH;
          y += COMPLETIONS_WINDOW_BORDER_WIDTH;
          width -= COMPLETIONS_WINDOW_BORDER_WIDTH * 2.0;
          height -= COMPLETIONS_WINDOW_BORDER_WIDTH * 2.0;

          sr_draw_rect(&sr, x, y, width, height, BG_COLOR, 1.0);

          f32 y_limit = y + height;

          y += BUFFER_PADDING * 0.5;

          sr_draw_rect(&sr, x, y, width, (f32) editor.font_scale, FG_COLOR, 1.0);

          x += BUFFER_PADDING * 0.5;

          ptr.x_lower_limit = x;
          ptr.x_higher_limit = x + width;

          tr_set_bg_color(&ptr, FG_COLOR);
          tr_set_fg_color(&ptr, BG_COLOR);

          for (u32 i = editor.completions_scroll;
               i < editor.actual_completions.len &&
                 y + (f32) editor.font_scale <= y_limit;
               ++i) {
            Completion *completion = editor.actual_completions.items + i;
            tr_draw_text(&ptr, completion->wsb.items, completion->wsb.len, x, y);
            y += (f32) editor.font_scale;

            if (i == editor.completions_scroll) {
              tr_set_bg_color(&ptr, BG_COLOR);
              tr_set_fg_color(&ptr, FG_COLOR);
            }
          }
        }
      }
    }

    f32 target_palette_alpha = (f32) (editor.mode == JetModeCommandPalette);
#if PALETTE_FADE
    f32 t;
    if (editor.mode == JetModeCommandPalette)
      t = window->delta_time * PALETTE_FADE_IN_SPEED;
    else
      t = window->delta_time * PALETTE_FADE_OUT_SPEED;
    editor.palette_alpha =
      editor.palette_alpha * (1.0 - t) + target_palette_alpha * t;
#else
    editor.palette_alpha = target_palette_alpha;
#endif

    {
      // Rendering command palette
      WideStr line = buffer_get_current_line(editor_current_buffer(&editor));

      tr_set_bg_color(&ptr, BG_COLOR);
      tr_set_fg_color(&ptr, FG_COLOR);

      ptr.x_lower_limit =
        window->width * (1.0 - PALETTE_WIDTH_FACTOR) * 0.5 +
        PALETTE_BORDER_WIDTH + BUFFER_PADDING;
      ptr.x_higher_limit =
        ptr.x_lower_limit +
        window->width * PALETTE_WIDTH_FACTOR -
        PALETTE_BORDER_WIDTH * 2.0 - BUFFER_PADDING * 2.0;

      // Shadow
      sr_draw_rounded_rect(&sr,
                           window->width * (1.0 - PALETTE_WIDTH_FACTOR) * 0.5 + PALETTE_SHADOW_OFFSET,
                           window->height * (1.0 - PALETTE_HEIGHT_FACTOR) * 0.5 + PALETTE_SHADOW_OFFSET,
                           window->width * PALETTE_WIDTH_FACTOR,
                           window->height * PALETTE_HEIGHT_FACTOR * editor.palette_alpha,
                           PALETTE_BORDER_RADIUS,
                           SHADOW_COLOR * editor.palette_alpha,
                           true);
      // Border
      sr_draw_rounded_rect(&sr,
                           window->width * (1.0 - PALETTE_WIDTH_FACTOR) * 0.5,
                           window->height * (1.0 - PALETTE_HEIGHT_FACTOR) * 0.5,
                           window->width * PALETTE_WIDTH_FACTOR,
                           window->height * PALETTE_HEIGHT_FACTOR * editor.palette_alpha,
                           PALETTE_BORDER_RADIUS, FG_COLOR,
                           editor.palette_alpha, false);
      // Inner
      sr_draw_rounded_rect(&sr,
                           window->width * (1.0 - PALETTE_WIDTH_FACTOR) * 0.5 + PALETTE_BORDER_WIDTH,
                           window->height * (1.0 - PALETTE_HEIGHT_FACTOR) * 0.5 + PALETTE_BORDER_WIDTH,
                           window->width * PALETTE_WIDTH_FACTOR - PALETTE_BORDER_WIDTH * 2.0,
                           (window->height * PALETTE_HEIGHT_FACTOR - PALETTE_BORDER_WIDTH * 2.0) * editor.palette_alpha,
                           PALETTE_BORDER_RADIUS - PALETTE_BORDER_WIDTH, BG_COLOR,
                           editor.palette_alpha, false);
      // Separator
      sr_draw_rect(&sr,
                   window->width * (1.0 - PALETTE_WIDTH_FACTOR) * 0.5,
                   window->height * (1.0 - PALETTE_HEIGHT_FACTOR) * 0.5 + BUFFER_PADDING * 2.0 + PALETTE_BORDER_WIDTH + (f32) editor.font_scale,
                   window->width * PALETTE_WIDTH_FACTOR,
                   PALETTE_BORDER_WIDTH,
                   FG_COLOR, editor.palette_alpha);

      if (editor.palette_alpha >= 0.5) {
        f32 line0_width =
          tr_measure_text(&ptr, line.ptr, editor.palette_buffer.cursor_col);

        f32 line1_width;
        if (editor.palette_buffer.cursor_col < line.len) {
          line1_width =
            tr_measure_text(&ptr, line.ptr, editor.palette_buffer.cursor_col + 1);
        } else {
          u32 space = U' ';
          line1_width =
            tr_measure_text(&ptr, line.ptr, editor.palette_buffer.cursor_col) +
            tr_measure_text(&ptr, &space, 1);
        }

        if (line0_width - editor.palette_scroll_x < 0.0)
          editor.palette_scroll_x = line0_width;
        else if (line1_width - editor.palette_scroll_x >
                 window->width * PALETTE_WIDTH_FACTOR -
                 PALETTE_BORDER_WIDTH * 2.0 -
                 BUFFER_PADDING * 2.0)
          editor.palette_scroll_x =
            line1_width -
            (window->width * PALETTE_WIDTH_FACTOR -
             PALETTE_BORDER_WIDTH * 2.0 -
             BUFFER_PADDING * 2.0);

        tr_draw_line(&ptr, line.ptr, line.len,
                     window->width * (1.0 - PALETTE_WIDTH_FACTOR) * 0.5 + BUFFER_PADDING + PALETTE_BORDER_WIDTH - editor.palette_scroll_x,
                     window->height * (1.0 - PALETTE_HEIGHT_FACTOR) * 0.5 + BUFFER_PADDING + PALETTE_BORDER_WIDTH,
                     INFINITY, NULL);

        editor.options = editor.provider->get_opts(&editor, line);

        if (editor.palette_scroll_y > editor.selected_option)
          editor.palette_scroll_y = editor.selected_option;

        for (u32 i = editor.palette_scroll_y; i < editor.options.len; ++i) {
          PaletteOption *option = editor.options.items + i;
          f32 x = window->width * (1.0 - PALETTE_WIDTH_FACTOR) * 0.5 + BUFFER_PADDING + PALETTE_BORDER_WIDTH;
          f32 y = window->height * (1.0 - PALETTE_HEIGHT_FACTOR) * 0.5 + BUFFER_PADDING * 3.0 + PALETTE_BORDER_WIDTH * 2.0 + (f32) editor.font_scale * (i + 1 - editor.palette_scroll_y);

          if (window->height - y - (f32) editor.font_scale < window->height * (1.0 - PALETTE_HEIGHT_FACTOR) * 0.5 + BUFFER_PADDING + PALETTE_BORDER_WIDTH * 2.0) {
            if (i <= editor.selected_option)
              ++editor.palette_scroll_y;
            break;
          }

          if (i == editor.selected_option) {
            tr_set_bg_color(&ptr, option->fg_r, option->fg_g, option->fg_b);
            tr_set_fg_color(&ptr, option->bg_r, option->bg_g, option->bg_b);

            sr_draw_rect(&sr,
                         window->width * (1.0 - PALETTE_WIDTH_FACTOR) * 0.5 + PALETTE_BORDER_WIDTH,
                         y,
                         window->width * PALETTE_WIDTH_FACTOR - PALETTE_BORDER_WIDTH * 2.0,
                         (f32) editor.font_scale,
                         ACC_COLOR, editor.palette_alpha);
          } else {
            tr_set_bg_color(&ptr, option->bg_r, option->bg_g, option->bg_b);
            tr_set_fg_color(&ptr, option->fg_r, option->fg_g, option->fg_b);
          }

          tr_draw_text(&ptr, option->name.ptr, option->name.len, x, y);
        }
      }
    }

    if (editor.mode == JetModeSearch) {
      tr_set_bg_color(&ptr, ALT_BG_COLOR);
      tr_set_fg_color(&ptr, ALT_FG_COLOR);

      ptr.x_lower_limit = BUFFER_PADDING;
      ptr.x_higher_limit = window->width - BUFFER_PADDING;

      WideStr line = buffer_get_current_line(&editor.search_buffer);

      f32 line0_width =
        tr_measure_text(&ptr, line.ptr, editor.search_buffer.cursor_col);

      f32 line1_width;
      if (editor.search_buffer.cursor_col < line.len) {
        line1_width =
          tr_measure_text(&ptr, line.ptr, editor.search_buffer.cursor_col + 1);
      } else {
        u32 space = U' ';
        line1_width =
          tr_measure_text(&ptr, line.ptr, editor.search_buffer.cursor_col) +
          tr_measure_text(&ptr, &space, 1);
      }

      if (line0_width - editor.search_scroll_x < 0.0)
        editor.search_scroll_x = line0_width;
      else if (line1_width - editor.search_scroll_x >
               window->width - BUFFER_PADDING)
        editor.search_scroll_x = line1_width - (window->width - BUFFER_PADDING);

      f32 y = window->height - ((f32) editor.font_scale + BUFFER_PADDING);

      sr_draw_rect(&sr,
                   0.0,
                   y,
                   window->width,
                   (f32) editor.font_scale + BUFFER_PADDING,
                   ALT_BG_COLOR, 1.0);

      y += BUFFER_PADDING * 0.5;

      f32 x = BUFFER_PADDING - editor.search_scroll_x;

      tr_draw_line(&ptr, line.ptr, line.len, x, y, INFINITY, NULL);
    }

    if (editor.mode != JetModeSearch) {
      // Rendering status bar

      str.x_lower_limit = BUFFER_PADDING;
      str.x_higher_limit = window->width - BUFFER_PADDING;

      tr_set_bg_color(&str, ALT_BG_COLOR);
      tr_set_fg_color(&str, ALT_FG_COLOR);

      f32 y = window->height - ((f32) status_font_scale + BUFFER_PADDING);

      sr_draw_rect(&sr,
                   0.0,
                   y,
                   window->width,
                   (f32) status_font_scale + BUFFER_PADDING,
                   ALT_BG_COLOR, 1.0);

      y += BUFFER_PADDING * 0.5;

      u32 buffer[512];
      static_assert(sizeof(u32) == sizeof(wchar_t));
      u32 len = swprintf((i32 *) buffer, ARRAY_LEN(buffer), L"%u:%u",
                         CURRENT_BUFFER().cursor_row + 1,
                         CURRENT_BUFFER().cursor_col + 1);
      tr_draw_text(&str, buffer, len, BUFFER_PADDING, y);

      if (editor.jwrap ||
          editor.errors.len > 0 ||
          editor.warnings.len > 0 ||
          editor.infos.len > 0) {
        len = 0;
        static_assert(sizeof(u32) == sizeof(wchar_t));
        len += swprintf((i32 *) buffer + len, ARRAY_LEN(buffer) - len,
                        L"%u", editor.errors.len);
        u32 len0 = len;
        buffer[len++] = U':';
        u32 len1 = len;
        static_assert(sizeof(u32) == sizeof(wchar_t));
        len += swprintf((i32 *) buffer + len, ARRAY_LEN(buffer) - len,
                        L"%u", editor.warnings.len);
        u32 len2 = len;
        buffer[len++] = U':';
        u32 len3 = len;
        static_assert(sizeof(u32) == sizeof(wchar_t));
        len += swprintf((i32 *) buffer + len, ARRAY_LEN(buffer) - len,
                        L"%u", editor.infos.len);
        u32 len4 = len;

        f32 x = (window->width - tr_measure_text(&str, buffer, len)) * 0.5 - BUFFER_PADDING;
        tr_set_fg_color(&str, ERROR_COLOR);
        tr_draw_text(&str, buffer, len0, x, y);
        x += tr_measure_text(&str, buffer + len0, len1 - len0);
        tr_set_fg_color(&str, ALT_FG_COLOR);
        tr_draw_text(&str, buffer + len0, len1 - len0, x, y);
        x += tr_measure_text(&str, buffer + len1, len2 - len1);
        tr_set_fg_color(&str, WARN_COLOR);
        tr_draw_text(&str, buffer + len1, len2 - len1, x, y);
        x += tr_measure_text(&str, buffer + len2, len3 - len2);
        tr_set_fg_color(&str, ALT_FG_COLOR);
        tr_draw_text(&str, buffer + len2, len3 - len2, x, y);
        x += tr_measure_text(&str, buffer + len3, len4 - len3);
        tr_set_fg_color(&str, INFO_COLOR);
        tr_draw_text(&str, buffer + len3, len4 - len3, x, y);
      }

      char *file_path = CURRENT_FILE_PATH();
      if (!file_path)
        file_path = "<no file>";
      len = 0;
      while (*file_path)
        buffer[len++] = *file_path++;
      if (CURRENT_BUFFER().is_dirty)
        buffer[len++] = U'^';
      tr_set_fg_color(&str, ALT_FG_COLOR);
      f32 x = window->width - tr_measure_text(&str, buffer, len) - BUFFER_PADDING;
      tr_draw_text(&str, buffer, len, x, y);
    }

    atlas_ensure_is_actual(&atlas);
    tr_end_frame(&tr);
    sr_end_frame(&sr);
    tr_end_frame(&str);
    tr_end_frame(&ptr);
    vik_end_frame(executor);

    winx_draw(window);
  }

  cns_destroy(cns);

  remove_file(socket_path);

  if (editor.actual_completions.items)
    free(editor.actual_completions.items);
  buffer_delete(&editor.palette_buffer);
  buffer_delete(&editor.search_buffer);
  if (editor.provider)
    editor.provider->free_opts(editor.options);
  for (u32 i = 0; i < editor.main_buffers.len; ++i) {
    buffer_delete(&editor.main_buffers.items[i].buffer);
    if (editor.main_buffers.items[i].file_path)
      free(editor.main_buffers.items[i].file_path);
    if (editor.main_buffers.items[i].abs_file_path.ptr)
      free(editor.main_buffers.items[i].abs_file_path.ptr);
    if (editor.main_buffers.items[i].errors.items)
      free(editor.main_buffers.items[i].errors.items);
    if (editor.main_buffers.items[i].warnings.items)
      free(editor.main_buffers.items[i].warnings.items);
    if (editor.main_buffers.items[i].infos.items)
      free(editor.main_buffers.items[i].infos.items);
    for (u32 j = 0; j < editor.main_buffers.items[i].completion_lines.len; ++j) {
      Completions *completions = editor.main_buffers.items[i].completion_lines.items + j;
      for (u32 k = 0; k < completions->len; ++k)
        free(completions->items[k].wsb.items);
      if (completions->items)
        free(completions->items);
    }
    if (editor.main_buffers.items[i].completion_lines.items)
      free(editor.main_buffers.items[i].completion_lines.items);
    highlighter_delete(&editor.main_buffers.items[i].highlighter);
  }
  if (editor.main_buffers.items)
    free(editor.main_buffers.items);
  editor_clear_entries(&editor);

  sr_delete(&sr);
  tr_delete(&ptr);
  tr_delete(&str);
  tr_delete(&tr);
  atlas_delete(&atlas);
  vik_delete_executor(executor);
  vik_delete_instance(instance);

  winx_destroy_window(window);
  winx_cleanup(winx);

  return 0;
}
