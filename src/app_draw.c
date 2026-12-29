/* Drawing, the shader passes, and kitty graphics re-emission. Split from app.c. */
#define _GNU_SOURCE
#include "app.h"

#include <ghostty/vt.h>
#include <ctype.h>
#include <limits.h>
#include <stdarg.h>
#include <time.h>
#include <sys/stat.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "expr.h"
#include "json.h"
#include "version.h"
#include "graphics.h"
#include "kdl.h"
#include "app_internal.h"

/* ---- drawing ------------------------------------------------------------ */

/* ---- compact: shared borders -------------------------------------------
 *
 * Compact packs panes flush against 1-cell divider lines and rings the tab
 * with one outer frame, instead of giving every pane its own border across a
 * gap. The lines are drawn as *strokes*: each write says which of the cell's
 * four edges it needs (up/down/left/right), reads what is already there, and
 * writes the union — so a divider running into the outer frame makes a ├ and
 * two dividers crossing make a ┼ without anyone computing junctions. A cell
 * holding anything that is not a line (a title, a button) is left alone, so
 * a re-stroke — the focused pane's ring in the frame colour — can run over a
 * finished row and recolour exactly the lines. */

enum { BX_U = 1, BX_D = 2, BX_L = 4, BX_R = 8 };

/* The glyph for a set of edge bits. Corners — exactly one arm each way —
 * follow `rounded`, the same choice the classic frame makes; a tee or a
 * cross has no rounded form. */
static const char *box_glyph(uint8_t bits) {
  switch (bits) {
  case BX_L | BX_R: return "\u2500";                          /* ─ */
  case BX_U | BX_D: return "\u2502";                          /* │ */
  case BX_D | BX_R: return CFG.rounded ? "\u256d" : "\u250c"; /* ┌ */
  case BX_D | BX_L: return CFG.rounded ? "\u256e" : "\u2510"; /* ┐ */
  case BX_U | BX_R: return CFG.rounded ? "\u2570" : "\u2514"; /* └ */
  case BX_U | BX_L: return CFG.rounded ? "\u256f" : "\u2518"; /* ┘ */
  case BX_U | BX_D | BX_R: return "\u251c";                   /* ├ */
  case BX_U | BX_D | BX_L: return "\u2524";                   /* ┤ */
  case BX_D | BX_L | BX_R: return "\u252c";                   /* ┬ */
  case BX_U | BX_L | BX_R: return "\u2534";                   /* ┴ */
  case BX_U | BX_D | BX_L | BX_R: return "\u253c";            /* ┼ */
  case BX_U: return "\u2575";                                 /* ╵ */
  case BX_D: return "\u2577";                                 /* ╷ */
  case BX_L: return "\u2574";                                 /* ╴ */
  case BX_R: return "\u2576";                                 /* ╶ */
  default: return " ";
  }
}

/* And back: the edge bits of what a cell already holds, or 0 for anything
 * that is not one of our lines. The dashed variants count — a drop-target's
 * dashes are still the boundary they replaced — and both corner styles do,
 * so `rounded` cannot confuse the union. */
static uint8_t box_bits_of(const cell_t *c) {
  if (!c || c->len != 3) return 0;
  static const struct {
    const char *g;
    uint8_t bits;
  } tab[] = {
      {"\u2500", BX_L | BX_R},
      {"\u2502", BX_U | BX_D},
      {"\u2504", BX_L | BX_R},
      {"\u2506", BX_U | BX_D},
      {"\u250c", BX_D | BX_R},
      {"\u256d", BX_D | BX_R},
      {"\u2510", BX_D | BX_L},
      {"\u256e", BX_D | BX_L},
      {"\u2514", BX_U | BX_R},
      {"\u2570", BX_U | BX_R},
      {"\u2518", BX_U | BX_L},
      {"\u256f", BX_U | BX_L},
      {"\u251c", BX_U | BX_D | BX_R},
      {"\u2524", BX_U | BX_D | BX_L},
      {"\u252c", BX_D | BX_L | BX_R},
      {"\u2534", BX_U | BX_L | BX_R},
      {"\u253c", BX_U | BX_D | BX_L | BX_R},
      {"\u2575", BX_U},
      {"\u2577", BX_D},
      {"\u2574", BX_L},
      {"\u2576", BX_R},
  };
  for (size_t i = 0; i < sizeof tab / sizeof *tab; i++)
    if (memcmp(c->text, tab[i].g, 3) == 0) return tab[i].bits;
  return 0;
}

/* One stroke into one cell: union with whatever line is there, and never
 * clobber anything that is not a line — which is what lets a focus re-stroke
 * run over a row that already carries a title. `create` false additionally
 * refuses blank cells: a junction extension and a focus ring only ever join
 * or recolour lines this pass drew, and must not leave stray stumps where
 * there is no line to meet — the rows the minimised bar owns, say. */
static void stroke(screen_t *s, uint16_t x, uint16_t y, uint8_t bits,
                   color_t fg, uint16_t attrs, bool create) {
  cell_t *c = screen_at(s, x, y);
  if (!c) return;
  uint8_t have = box_bits_of(c);
  if (!have && !(create && c->len == 1 && c->text[0] == ' ')) return;
  screen_text(s, x, y, box_glyph((uint8_t)(have | bits)), fg, NO_COLOR, attrs);
}

/* The ring one cell outside `r`: the four lines a compact pane sits inside.
 * Drawn (`create`) for the tab area it is the outer frame; re-stroked for
 * the focused pane it *recolours* its stretch of the shared lines — junction
 * glyphs included — and adds no arms of its own: any bit the ring would add
 * is an arm pointing at a line that is not there, which is exactly the state
 * (a pane sitting on the minimised bar's rows) where nothing should be
 * drawn. */
static void stroke_ring(screen_t *s, rect_t r, color_t fg, uint16_t attrs,
                        bool create) {
  if (!r.x || !r.y || !r.w || !r.h) return;
  uint16_t x0 = (uint16_t)(r.x - 1), x1 = (uint16_t)(r.x + r.w);
  uint16_t y0 = (uint16_t)(r.y - 1), y1 = (uint16_t)(r.y + r.h);
  for (uint16_t x = x0; x <= x1; x++) {
    uint8_t h =
        create ? (uint8_t)((x > x0 ? BX_L : 0) | (x < x1 ? BX_R : 0)) : 0;
    stroke(s, x, y0, h, fg, attrs, create);
    stroke(s, x, y1, h, fg, attrs, create);
  }
  for (uint16_t y = y0; y <= y1; y++) {
    uint8_t v =
        create ? (uint8_t)((y > y0 ? BX_U : 0) | (y < y1 ? BX_D : 0)) : 0;
    stroke(s, x0, y, v, fg, attrs, create);
    stroke(s, x1, y, v, fg, attrs, create);
  }
}

/* Is this pane drawn compact? The mode is global but the treatment is not:
 * a float is an overlay and keeps the classic frame that lifts it off the
 * page, and a flattened or zoomed tab is showing one pane on its own —
 * nothing is packed against anything, so the pane keeps its own edges. */
static bool compact_pane(app_t *a, const node_t *leaf) {
  return CFG.compact && !leaf->floating && !leaf->collapsed && !a->flattened &&
         a->ntabs && !cur(a)->zoom;
}

/* Does this side of the rect sit on the tab's outer frame? Interior sides
 * are shared dividers — resize handles their whole length — and only the
 * outer frame keeps the click-to-split border verbs. Geometric on purpose:
 * when the minimised bar eats the bottom rows, the panes above it touch no
 * line, and offering a split target on the bar's cells would be a lie. */
static bool edge_outer(app_t *a, rect_t r, char side) {
  rect_t ar = app_tab_area(a);
  switch (side) {
  case 'l': return r.x == ar.x;
  case 'r': return (uint16_t)(r.x + r.w) == (uint16_t)(ar.x + ar.w);
  case 't': return r.y == ar.y;
  default: return (uint16_t)(r.y + r.h) == (uint16_t)(ar.y + ar.h);
  }
}

/* A plain rule goes dashed, and anything else — a junction, a title, a blank
 * — stays: how a compact pane's stretch of the shared lines says "you could
 * drop here" without redrawing glyphs its neighbours also own. */
static void dash_rule(screen_t *s, uint16_t x, uint16_t y, color_t fg,
                      uint16_t attrs) {
  cell_t *c = screen_at(s, x, y);
  if (!c || c->len != 3) return;
  if (memcmp(c->text, "\u2500", 3) == 0)
    screen_text(s, x, y, "\u2504", fg, NO_COLOR, attrs);
  else if (memcmp(c->text, "\u2502", 3) == 0)
    screen_text(s, x, y, "\u2506", fg, NO_COLOR, attrs);
}

/* A pane's own status line and buttons, drawn in its bottom frame row.
 *
 * Two things end up here, because they are the same thing: what a *live* pane
 * asked for over OSC 5577, and what a *dead* one is offered instead. A dead
 * pane's own buttons are inert — clicking one would write a click report into
 * a pty that is closed — so the row is given over to the two verbs that do
 * still mean something: run it again, or let it go. Same row, same shape,
 * same budgeting, so a dead pane is not a second kind of frame.
 *
 * Buttons are budgeted from the right *before* the status text gets any
 * columns, and each registers its hit as it is painted — the same rule the
 * frame's own buttons follow, for the same reason. Rightmost is last in the
 * list, so what drops off a narrow frame is what is listed first: `close`
 * outlives `re-run`, because being unable to dismiss a dead pane is a trap
 * and being unable to re-run one is an inconvenience. */
struct row_btn {
  char label[40];
  char action[48];
};

/* The search bar, on the row the epitaph and the OSC 5577 status use: the
 * bottom border on a classic frame, the last content row in compact. It wins
 * the whole row while it is up -- a query and a status would be two sentences
 * on one line -- and comes back the moment the search closes.
 *
 * Left, the field: `/ query█`, in the rename editor's colours, because it is
 * the same kind of thing (typing that is not going to the program) and should
 * announce itself the same way. Right, the answer: `k of n`, or `no matches`,
 * which is the difference between "narrow it" and "it is not there". */
static bool draw_search_bar(app_t *a, screen_t *s, node_t *leaf) {
  if (!a->searching || a->search_id != leaf->id) return false;
  rect_t r = leaf->rect;
  if (r.w < 8 || r.h < 3) return true; /* too small to draw, still claimed */
  uint16_t y = (uint16_t)(r.y + r.h - 1);
  uint16_t left = (uint16_t)(r.x + 1), right = (uint16_t)(r.x + r.w - 1);

  /* The counter first, so the field knows what is left. Only when there is a
   * needle: `0 of 0` under an empty field would be an answer to a question
   * nobody asked yet. */
  uint16_t cx = right;
  if (a->search_buf[0]) {
    size_t idx = 0, total = 0;
    bool selected = pane_search_pos(leaf->pane, &idx, &total);
    char count[48];
    if (selected)
      snprintf(count, sizeof count, " %zu of %zu ", idx + 1, total);
    else if (total)
      snprintf(count, sizeof count, " %zu ", total);
    else
      snprintf(count, sizeof count, " no matches ");
    uint16_t cw = cells(count);
    if (left + cw + 6 < right) { /* only when a usable field remains */
      cx = (uint16_t)(right - cw);
      screen_text(s, cx, y, count, total ? HINT_C : DEAD_C, NO_COLOR,
                  total ? 0 : ATTR_BOLD);
    }
  }

  /* The field: head scrolled off when too long, whole characters only --
   * the cursor is the one thing that must stay on screen while typing. */
  char buf[160];
  int len = snprintf(buf, sizeof buf, " / %s\u2588 ", a->search_buf);
  if (len < 0) len = 0;
  if ((size_t)len >= sizeof buf) len = (int)strlen(buf);
  uint16_t avail = (uint16_t)(cx > left ? cx - left : 0);
  if (len > (int)avail) {
    size_t off = (size_t)(len - (int)avail);
    while (off < (size_t)len && ((unsigned char)buf[off] & 0xC0) == 0x80) off++;
    memmove(buf, buf + off, (size_t)len - off + 1);
    len = (int)((size_t)len - off);
  }
  uint16_t drawn = screen_text(s, left, y, buf, RENAME_FG, RENAME_BG, 0);
  /* Claims its cells, like the epitaph: not a button, but owning the row is
   * what keeps the armed split guide from ruling a line through the query --
   * and what lets a click on the bar be "not away", so it does not commit. */
  if (drawn) {
    char action[48];
    snprintf(action, sizeof action, "search:%u", leaf->id);
    hit_add(&s->hits, left, y, drawn, 1, action);
  }
  return true;
}

/* Tint the pane's on-screen search matches. The current match is painted in
 * its own colour and made bold; the rest share the plain match colour. Our
 * own inverse is cleared on the cells we touch, so a match landing on selected
 * text reads as a match rather than a double-negative. */
static void draw_search_marks(app_t *a, screen_t *s, node_t *n) {
  if (!a->searching || a->search_id != n->id || !n->pane) return;
  pane_mark_t marks[256];
  size_t nm = pane_search_marks(n->pane, marks, 256);
  for (size_t i = 0; i < nm; i++) {
    if (marks[i].row >= n->content.h) continue;
    uint16_t y = (uint16_t)(n->content.y + marks[i].row);
    color_t fg = marks[i].current ? SEARCH_CUR_FG : SEARCH_FG;
    color_t bg = marks[i].current ? SEARCH_CUR_BG : SEARCH_BG;
    for (uint16_t x = marks[i].x0; x <= marks[i].x1 && x < n->content.w; x++) {
      cell_t *c = screen_at(s, (uint16_t)(n->content.x + x), y);
      if (!c) continue;
      c->fg = fg;
      c->bg = bg;
      c->attrs &= (uint16_t)~ATTR_INVERSE;
      if (marks[i].current) c->attrs |= ATTR_BOLD;
    }
  }
}

/* Underline the path a ctrl+click here would open (open_hover). Only the
 * underline is added: the text keeps its own colours, so it reads as "this is
 * a link" rather than as a highlight that means something else. */
static void draw_hover_path(app_t *a, screen_t *s, node_t *n) {
  const open_hover_t *h = &a->hover_path;
  if (!h->on || h->pane != n->id || !(CFG.open_hover & OPEN_HOVER_UNDERLINE))
    return;
  for (size_t i = 0; i < h->nruns; i++) {
    if (h->runs[i].row >= n->content.h) continue;
    uint16_t y = (uint16_t)(n->content.y + h->runs[i].row);
    for (uint16_t x = h->runs[i].x0; x <= h->runs[i].x1 && x < n->content.w;
         x++) {
      cell_t *c = screen_at(s, (uint16_t)(n->content.x + x), y);
      if (c) c->attrs |= ATTR_UNDERLINE;
    }
  }
}

static void draw_pane_status(app_t *a, screen_t *s, node_t *leaf, color_t fg,
                             bool focused) {
  if (draw_search_bar(a, s, leaf)) return;

  struct row_btn row[8];
  size_t nbtn = 0;
  char status[256] = {0};
  bool dead = !pane_alive(leaf->pane) && !pane_suspended(leaf->pane);

  if (dead) {
    snprintf(row[nbtn].label, sizeof row[0].label, "re-run");
    snprintf(row[nbtn].action, sizeof row[0].action, "rerun:%u", leaf->id);
    nbtn++;
    snprintf(row[nbtn].label, sizeof row[0].label, "close");
    snprintf(row[nbtn].action, sizeof row[0].action, "close:%u", leaf->id);
    nbtn++;
    exit_words(leaf->pane, status, sizeof status);
  } else {
    const pane_button_t *btns = NULL;
    size_t n = pane_buttons(leaf->pane, &btns);
    for (size_t i = 0; i < n && nbtn < sizeof row / sizeof *row; i++) {
      snprintf(row[nbtn].label, sizeof row[0].label, "%s", btns[i].label);
      snprintf(row[nbtn].action, sizeof row[0].action, "btn:%u:%s", leaf->id,
               btns[i].id);
      nbtn++;
    }
    snprintf(status, sizeof status, "%s", pane_status(leaf->pane));
  }
  if (!nbtn && !*status) return;

  rect_t r = leaf->rect;
  if (r.w < 6 || r.h < 3) return;
  uint16_t y = (uint16_t)(r.y + r.h - 1);
  uint16_t left = (uint16_t)(r.x + 1), right = (uint16_t)(r.x + r.w - 1);

  /* right to left, so a button that does not fit is simply not drawn */
  uint16_t x = right;
  for (size_t i = nbtn; i-- > 0;) {
    uint16_t w = (uint16_t)(cells(row[i].label) + 2); /* [label] */
    if (x < left + w + 1) break;
    x = (uint16_t)(x - w - 1);
    char label[80];
    snprintf(label, sizeof label, "[%s]", row[i].label);
    bool hot = ptr_on(a, x, y, w, 1);
    uint16_t drawn =
        screen_text(s, x, y, label, focused || hot ? BTN_FG : fg,
                    focused || hot ? BTN_BG : BTN_BG_IDLE, hot ? ATTR_BOLD : 0);
    hit_add(&s->hits, x, y, drawn, 1, row[i].action);
  }

  if (*status && x > left + 1) {
    char buf[256];
    int len = snprintf(buf, sizeof buf, " %s ", status);
    uint16_t room = (uint16_t)(x - left);
    if (len > (int)room) {
      len = room;
      buf[len] = 0;
    }
    uint16_t drawn = screen_text(
        s, left, y, buf, dead ? DEAD_C : (focused ? TITLE_FOCUS : TITLE_IDLE),
        NO_COLOR, dead ? ATTR_BOLD : 0);
    /* Claims its cells, the way the name on the top row does. Nothing clicks it
     * -- an epitaph is not a button -- but owning the cells is what keeps the
     * armed split guide from ruling a line through the one sentence saying how
     * this pane died. */
    if (drawn) {
      char action[48];
      snprintf(action, sizeof action, "panestatus:%u", leaf->id);
      hit_add(&s->hits, left, y, drawn, 1, action);
    }
  }
}

/* The split handle: the middle of a border, and the only part of it that
 * splits.
 *
 * The whole side used to be the button, which reads well until you count the
 * accidents. A border is the longest target on a screen, it sits between two
 * things you did mean to click, and the cost of brushing it was a changed
 * layout. The gesture is worth keeping -- the side you click is the side the
 * pane arrives on, which no single glyph can say -- so what changes is the size
 * of the target: a *place* on the edge rather than the whole edge. The guide
 * (`draw_split_guide`) thickens it on hover and reads its rect back from the
 * hit list, so there is one opinion about where it is (D6: one geometry).
 *
 * Three cells is the floor the pane buttons already settled on, for the reason
 * written there: a one-cell target is a thing you miss with a mouse. Seven is
 * the ceiling, because a third of a tall pane's border is most of that border
 * again, and the accidents come back with it. */
static uint16_t split_handle_len(uint16_t span) {
  uint16_t len = (uint16_t)(span / 3);
  if (len < 3) len = 3;
  if (len > 7) len = 7;
  if (len > span) len = span;
  return len;
}

/* One side's handle. False when the side is too short to hold one, which is a
 * pane `split_fits` is about to refuse anyway. The top row is not here: its
 * placement depends on what the title and the buttons left, so draw_frame does
 * it once those are known.
 *
 * A compact pane's edges are the shared lines one cell outside its rect, so
 * `cf` moves the handle out there; the span is the pane's own stretch of the
 * line, junction cells excluded by construction since they sit beyond it. */
static bool split_handle(const node_t *leaf, char side, bool cf, rect_t *out) {
  rect_t r = leaf->rect;
  if (cf ? (r.w < 4 || r.h < 3 || !r.x || !r.y) : (r.w < 4 || r.h < 4))
    return false;
  bool vert = side == 'l' || side == 'r';
  /* The span leaves the corners out: a corner is where two gaps cross and is a
   * resize target already. */
  uint16_t span =
      vert ? (uint16_t)(r.h - (cf ? 0 : 2)) : (uint16_t)(r.w - (cf ? 0 : 2));
  if (span < 3) return false;
  uint16_t len = split_handle_len(span);
  uint16_t off = (uint16_t)((span - len) / 2);
  if (vert) {
    uint16_t bx =
        side == 'l' ? (cf ? (uint16_t)(r.x - 1) : r.x)
                    : (cf ? (uint16_t)(r.x + r.w) : (uint16_t)(r.x + r.w - 1));
    *out = (rect_t){bx, (uint16_t)(r.y + (cf ? 0 : 1) + off), 1, len};
  } else {
    uint16_t by = cf ? (uint16_t)(r.y + r.h) : (uint16_t)(r.y + r.h - 1);
    *out = (rect_t){(uint16_t)(r.x + (cf ? 0 : 1) + off), by, len, 1};
  }
  return true;
}

/* What a press on this side is called. The top row answers to `title:` because
 * it is the drag handle too, and one press has to be able to become either. */
static void split_handle_action(const node_t *leaf, char side, char *buf,
                                size_t cap) {
  if (side == 't')
    snprintf(buf, cap, "title:%u:t", leaf->id);
  else
    snprintf(buf, cap, "border:%u:%c", leaf->id, side);
}

/* And what the rest of that side is called: the part that arms the guide and
 * does nothing when pressed. The top row's rim is the drag handle, so it keeps
 * the plain `title:` name it always had. */
static void split_rim_action(const node_t *leaf, char side, char *buf,
                             size_t cap) {
  if (side == 't')
    snprintf(buf, cap, "title:%u", leaf->id);
  else
    snprintf(buf, cap, "brim:%u:%c", leaf->id, side);
}

/* The split guide, in two stages, because a hover answers two questions.
 *
 * Anywhere on the side: the edge goes heavy and the handle thickens. That says
 * *where to click*, which is the thing you cannot otherwise know now that the
 * whole edge is no longer the button.
 *
 * On the handle: the dashed line and the arrow as well, which say *what will
 * happen*. So sweeping a border shows you the button without also drawing a
 * boundary nobody asked about, and the hint (`hint_for`) follows the same
 * split -- it is the caption on the second stage, not the first.
 *
 * Drawn *after* the pane's content, because the dashed line crosses it: the
 * first version painted under the terminal and was invisible. Hover only, so
 * an idle frame stays quiet. */
static void draw_split_guide(app_t *a, screen_t *s, node_t *leaf) {
  if (!a->ptr_valid) return;
  if (a->drag.kind == DRAG_TITLE || a->drag.kind == DRAG_SELECT ||
      a->drag.kind == DRAG_EDGE)
    return; /* a drag in progress means the pointer is busy */

  /* Arm on dwell, not on contact: a pointer merely crossing a border on its
   * way somewhere else should not make the screen flash. Holding the button
   * on a border is intent, so that skips the wait. */
  if (a->drag.kind != DRAG_BORDER &&
      now_ms_() - a->ptr_still_since < CFG.hover_delay_ms)
    return;

  /* Ask the hit list where the pointer is, using the entries this very pass
   * registered for this pane. Drawing and hit-testing cannot disagree, and
   * neither can drawing and *the layout*. */
  const char *action = hit_test(&s->hits, a->ptr_x, a->ptr_y);
  if (!action) return;
  char side = 0;
  bool on_handle = false;
  char want[48];
  snprintf(want, sizeof want, "border:%u:", leaf->id);
  if (strncmp(action, want, strlen(want)) == 0) {
    side = action[strlen(want)];
    on_handle = true;
  } else {
    snprintf(want, sizeof want, "brim:%u:", leaf->id);
    if (strncmp(action, want, strlen(want)) == 0) {
      side = action[strlen(want)];
    } else {
      /* The top row, whose handle wears the `title:` name because a press
       * there can still become a drag. Matched with the terminator checked, or
       * pane 1 would answer for pane 12. */
      snprintf(want, sizeof want, "title:%u", leaf->id);
      size_t n = strlen(want);
      if (strncmp(action, want, n) == 0 && (!action[n] || action[n] == ':')) {
        side = 't';
        on_handle = action[n] == ':';
      }
    }
  }
  if (!side) return;

  /* Nothing is offered that cannot be delivered: below the floor this pane
   * would only collapse, so the border simply stops being a button. */
  if (!split_fits(leaf, side_dir(side))) return;

  rect_t r = leaf->rect;
  bool cf = compact_pane(a, leaf);
  if (cf ? (r.w < 4 || r.h < 3) : (r.w < 4 || r.h < 4)) return;
  uint16_t x1 = (uint16_t)(r.x + r.w - 1), y1 = (uint16_t)(r.y + r.h - 1);
  color_t hi = GUIDE;

  /* Stage one: the armed edge, on the cells the edge actually owns.
   *
   * A pane's name, its buttons and its scroll indicator all live on the top
   * border, and the first version ruled straight through them: the row went
   * unreadable exactly while the pointer was on it, and the handle looked as
   * though it had been dropped at random, because the title it sits beside had
   * been painted over. Asking the hit list which cells belong to this edge is
   * the same question the handle already asks two lines down, and it costs one
   * lookup per cell of one edge.
   *
   * The dead row's own buttons sit on the bottom border for the same reason, so
   * this is not a top-row special case. */
  char rim[48], act[48];
  split_rim_action(leaf, side, rim, sizeof rim);
  split_handle_action(leaf, side, act, sizeof act);
  if (side == 'l' || side == 'r') {
    uint16_t bx = side == 'l' ? (cf ? (uint16_t)(r.x - 1) : r.x)
                              : (cf ? (uint16_t)(r.x + r.w) : x1);
    uint16_t ylo = (uint16_t)(r.y + (cf ? 0 : 1));
    uint16_t yhi = cf ? (uint16_t)(r.y + r.h) : y1;
    for (uint16_t y = ylo; y < yhi; y++) {
      const char *own = hit_test(&s->hits, bx, y);
      if (own && (strcmp(own, rim) == 0 || strcmp(own, act) == 0))
        screen_text(s, bx, y, "\u2503", hi, NO_COLOR, ATTR_BOLD);
    }
  } else {
    uint16_t by = side == 't' ? (cf ? (uint16_t)(r.y - 1) : r.y)
                              : (cf ? (uint16_t)(r.y + r.h) : y1);
    uint16_t xlo = (uint16_t)(r.x + (cf ? 0 : 1));
    uint16_t xhi = cf ? (uint16_t)(r.x + r.w) : x1;
    for (uint16_t x = xlo; x < xhi; x++) {
      const char *own = hit_test(&s->hits, x, by);
      if (own && (strcmp(own, rim) == 0 || strcmp(own, act) == 0))
        screen_text(s, x, by, "\u2501", hi, NO_COLOR, ATTR_BOLD);
    }
  }

  /* The handle, made heavier, and — where that means claiming a cell the pane
   * was using — the hit for it registered here, because *this* is the frame in
   * which it is that size.
   *
   * Only the upright sides grow. A cell is about twice as tall as it is wide
   * (`gap_aspect`, and the split picker leans on the same fact), so one extra
   * column is a nudge and one extra row is a slab: a two-row bar across a top or
   * bottom border reads as a wall rather than as a thicker line, and eats a row
   * of somebody's output to say so. The block glyph is already the heaviest
   * thing a single cell can draw, and against `━` it is unmistakable, so a
   * horizontal handle stays one row and says it with ink instead of size.
   *
   * The rect is read back from the list rather than recomputed: draw_frame
   * placed it, and for the top row it places it wherever the title and the
   * buttons left room, so recomputing it here would be a second opinion about
   * where it is. Each cell is then painted only if the list still says it
   * belongs to the handle, which is what keeps a block off the pane's name.
   * Drawing asks the question the click is going to ask. */
  const hit_t *core = hit_find(&s->hits, act);
  if (core) {
    rect_t h = {core->x, core->y, core->w, core->h};
    if (side == 'l' || side == 'r') {
      uint16_t in = side == 'l' ? (uint16_t)(h.x + 1) : (uint16_t)(h.x - 1);
      hit_add(&s->hits, in, h.y, 1, h.h, act);
      if (in < h.x) h.x = in;
      h.w = 2;
    }
    /* The button carries its own verb. The arrow used to ride the dashed line,
     * which put the two halves of the message in two places: the handle said
     * *press here* and something over in the middle of the pane said *this is
     * what happens*. On the handle it is one object that explains itself, and it
     * is legible from the first stage -- brushing an edge now tells you which way
     * that button splits without drawing a boundary you did not ask about.
     *
     * Knocked out of the bar with ATTR_INVERSE rather than drawn in a second
     * colour: the block is solid `guide`, so a `guide` glyph on top of it would
     * be invisible, and inverting spends no new theme knob to get contrast that
     * follows whatever colour you set.
     *
     * Pointers rather than the matching triangles for left and right: U+25C0 and
     * U+25B6 carry emoji presentation and terminals widely render them
     * double-width, and screen_text books every chrome glyph as one cell — so a
     * cell that draws as two would shift the rest of the row. U+25B2 is already
     * the scroll indicator, so the vertical pair is known good here. */
    const char *arrow = side == 'l'   ? "\u25c4"
                        : side == 'r' ? "\u25ba"
                        : side == 't' ? "\u25b2"
                                      : "\u25bc";
    /* Along the handle it goes in the middle, which is where the pointer is
     * aiming. Across it, on the edge's own cell rather than the one over the
     * content: the arrow marks a boundary, and the boundary lands on the frame.
     * That distinction only exists on the upright pair, since those are the two
     * that grew a second cell. */
    bool vert = side == 'l' || side == 'r';
    uint16_t ax = vert ? (side == 'l' ? h.x : (uint16_t)(h.x + h.w - 1))
                       : (uint16_t)(h.x + h.w / 2);
    uint16_t ay = vert ? (uint16_t)(h.y + h.h / 2) : h.y;
    for (uint16_t y = h.y; y < h.y + h.h; y++) {
      for (uint16_t x = h.x; x < h.x + h.w; x++) {
        const char *own = hit_test(&s->hits, x, y);
        if (!own || strcmp(own, act) != 0) continue;
        bool tip = x == ax && y == ay;
        screen_text(s, x, y, tip ? arrow : "\u2588", hi, NO_COLOR,
                    tip ? (uint16_t)(ATTR_BOLD | ATTR_INVERSE) : ATTR_BOLD);
      }
    }
  }

  if (!on_handle) return;

  /* Stage two: where the new boundary lands, and nothing about direction -- the
   * handle is holding that end of the message now. A plain dashed line is also
   * the honest shape for it: it is the *edge* of the new pane, and an edge has
   * no middle worth marking. */
  if (side == 'l' || side == 'r') {
    uint16_t mid = (uint16_t)(r.x + r.w / 2);
    for (uint16_t y = (uint16_t)(r.y + 1); y < y1; y++)
      screen_text(s, mid, y, "\u254e", hi, NO_COLOR, 0);
  } else {
    uint16_t mid = (uint16_t)(r.y + r.h / 2);
    for (uint16_t x = (uint16_t)(r.x + 1); x < x1; x++)
      screen_text(s, x, mid, "\u254c", hi, NO_COLOR, 0);
  }
}

/* The drop zones: while a pane is being carried, the pane under the pointer
 * subdivides into a centre — today's swap, keeping the biggest target — and
 * four edge bands that mean "insert me beside this pane, on this side",
 * which is what turns dragging into re-layout. Bands are rects registered in
 * the hit list as they are painted, so the promise on screen and the drop on
 * release are the same rects; the corners go to the upright bands because
 * they are registered last, and the centre needs no entry at all — a
 * pointer that lands in no band falls through to the pane's own hit, which
 * is the swap it always was.
 *
 * Zones materialise only under the pointer: four bands of chrome on every
 * candidate during every drag would be noise, and the drop highlight has
 * always been a fact about the pane you are on. A side whose insert would
 * not fit (the same floor split_fits holds a border click to) simply never
 * registers, so the preview cannot promise what the drop cannot deliver.
 * The hovered band fills the half of the pane the drop would hand over —
 * where the pane will *be*, not where the button is. */
static void draw_drop_zones(app_t *a, screen_t *s, node_t *n) {
  if (a->drag.kind != DRAG_TITLE || !a->drag.moved) return;
  if (n->id == a->drag.src || n->floating) return;
  if (!a->ptr_valid) return;
  rect_t r = n->rect;
  if (r.w < 3 || r.h < 3) return;
  if (a->ptr_x < r.x || a->ptr_x >= r.x + r.w || a->ptr_y < r.y ||
      a->ptr_y >= r.y + r.h)
    return;

  /* A third of each dimension per band, so the centre is the remaining
   * third: big enough to hit without aiming, small enough that the bands —
   * the half of this feature you steer by — own most of the pane. It began
   * as quarters, and the first map of the result showed the swap owning
   * half of each axis: a target that big reads as dead space when you are
   * mid-drag hunting for a band. */
  uint16_t bw = r.w / 3 ? (uint16_t)(r.w / 3) : 1;
  uint16_t bh = r.h / 3 ? (uint16_t)(r.h / 3) : 1;

  /* Whether a side is offered. A drop beside a *sibling along that axis* is
   * a reorder — the dragged pane leaves the split it would rejoin, so the
   * child count never changes and there is nothing to fit; refusing it was
   * refusing the most ordinary drag there is, rearranging a row. Everything
   * else is a real insert and answers to the same floor a border click
   * does. (Still conservative across splits: a drop whose *source* leaving
   * would have made the room is not offered, because the offer would need
   * the speculative layout to prove.) */
  node_t *src = pane_by_id(a, a->drag.src);
  bool sib = src && src->parent && src->parent == n->parent;
  bool rows_ok =
      (sib && n->parent->dir == SPLIT_ROWS) || split_fits(n, SPLIT_ROWS);
  bool cols_ok =
      (sib && n->parent->dir == SPLIT_COLS) || split_fits(n, SPLIT_COLS);

  char action[48];
  /* Horizontal bands first, upright bands after: the corners resolve to a
   * column split, which is the axis a cell's shape makes roomier. */
  if (rows_ok) {
    snprintf(action, sizeof action, "drop:%u:t", n->id);
    hit_add(&s->hits, r.x, r.y, r.w, bh, action);
    snprintf(action, sizeof action, "drop:%u:b", n->id);
    hit_add(&s->hits, r.x, (uint16_t)(r.y + r.h - bh), r.w, bh, action);
  }
  if (cols_ok) {
    snprintf(action, sizeof action, "drop:%u:l", n->id);
    hit_add(&s->hits, r.x, r.y, bw, r.h, action);
    snprintf(action, sizeof action, "drop:%u:r", n->id);
    hit_add(&s->hits, (uint16_t)(r.x + r.w - bw), r.y, bw, r.h, action);
  }

  /* The fill, read back off the hits just registered so it cannot disagree
   * with what a release here would do. */
  const char *over = hit_test(&s->hits, a->ptr_x, a->ptr_y);
  char want[16];
  snprintf(want, sizeof want, "drop:%u:", n->id);
  if (!over || strncmp(over, want, strlen(want)) != 0) return;
  char side = over[strlen(want)];
  rect_t half = r;
  switch (side) {
  case 'l': half.w = (uint16_t)(r.w / 2); break;
  case 'r':
    half.w = (uint16_t)(r.w / 2);
    half.x = (uint16_t)(r.x + r.w - half.w);
    break;
  case 't': half.h = (uint16_t)(r.h / 2); break;
  default:
    half.h = (uint16_t)(r.h / 2);
    half.y = (uint16_t)(r.y + r.h - half.h);
    break;
  }
  shader_t fill;
  if (!shader_make(&fill, "tint", DROP_C, 110)) return;
  shade_ctx_t base = {
      .now_ms = now_ms_(),
      .default_fg = CFG.default_fg,
      .default_bg = CFG.default_bg,
  };
  shade_apply(s, &fill, 1, half, NULL, &base);
}

/* The float's answer to the split guide: hovering its border shows, in the
 * resize colour, which edges a grab there would move — one lit edge for a
 * side, two meeting at the pointer for a corner — and the pair stays lit
 * while the drag holds them. Without this the border was a working handle
 * that never said so, which is a control you have to already know about.
 *
 * The edges are read from float_edges_at, the same derivation the press and
 * the hint use, and each cell is painted only if the hit list says the
 * border still owns it — so the buttons and the epitaph on the bottom row
 * stay legible, the same question the split guide asks. Armed on the same
 * dwell, for the same reason: a pointer crossing a float on its way
 * somewhere else should not make the frame flash. */
static void draw_float_guide(app_t *a, screen_t *s, node_t *leaf) {
  if (!leaf->floating || leaf->collapsed || leaf->hidden) return;
  rect_t r = leaf->rect;
  if (r.w < 3 || r.h < 3) return;

  uint8_t e = 0;
  bool active = a->drag.kind == DRAG_FLOAT_RESIZE && a->drag.src == leaf->id;
  if (active) {
    e = a->drag.fedges;
  } else if (a->drag.kind == DRAG_NONE && a->ptr_valid) {
    if (now_ms_() - a->ptr_still_since < CFG.hover_delay_ms) return;
    const char *action = hit_test(&s->hits, a->ptr_x, a->ptr_y);
    if (!action) return;
    char want[24];
    snprintf(want, sizeof want, "border:%u:", leaf->id);
    bool mine = strncmp(action, want, strlen(want)) == 0;
    if (!mine) {
      snprintf(want, sizeof want, "brim:%u:", leaf->id);
      mine = strncmp(action, want, strlen(want)) == 0;
    }
    if (!mine) return;
    e = float_edges_at(leaf, a->ptr_x, a->ptr_y);
  }
  if (!e) return;

  uint16_t x1 = (uint16_t)(r.x + r.w - 1), y1 = (uint16_t)(r.y + r.h - 1);
  uint16_t attrs = ATTR_BOLD;

  /* A cell is painted only if the border owns it: brim or handle, either
   * name is the edge. */
  char rim[24], handle[24];
  for (int side = 0; side < 3; side++) {
    char c = "lrb"[side];
    uint8_t bit = c == 'l' ? FEDGE_L : c == 'r' ? FEDGE_R : FEDGE_B;
    if (!(e & bit)) continue;
    snprintf(rim, sizeof rim, "brim:%u:%c", leaf->id, c);
    snprintf(handle, sizeof handle, "border:%u:%c", leaf->id, c);
    if (c == 'b') {
      for (uint16_t x = r.x; x <= x1; x++) {
        const char *own = hit_test(&s->hits, x, y1);
        if (own && (strcmp(own, rim) == 0 || strcmp(own, handle) == 0))
          screen_text(s, x, y1, "\u2501", RESIZE_C, NO_COLOR, attrs);
      }
    } else {
      uint16_t bx = c == 'l' ? r.x : x1;
      for (uint16_t y = (uint16_t)(r.y + 1); y < y1; y++) {
        const char *own = hit_test(&s->hits, bx, y);
        if (own && (strcmp(own, rim) == 0 || strcmp(own, handle) == 0))
          screen_text(s, bx, y, "\u2503", RESIZE_C, NO_COLOR, attrs);
      }
    }
  }

  /* The double arrow at the grab point, hover only — mid-drag the pointer
   * has left the edge, and the lit edges following the hand are the
   * feedback. A corner gets none: two edges meeting at the pointer already
   * say "both ways", and no single glyph does. */
  bool corner = (e & (FEDGE_L | FEDGE_R)) && (e & (FEDGE_T | FEDGE_B));
  if (!active && !corner)
    screen_text(s, a->ptr_x, a->ptr_y,
                (e & (FEDGE_L | FEDGE_R)) ? "\u21d4" : "\u21d5", RESIZE_C,
                NO_COLOR, ATTR_BOLD);
}

static void draw_frame(app_t *a, screen_t *s, node_t *leaf) {
  rect_t r = leaf->rect;
  /* Compact wears no frame of its own: the lines were drawn by
   * draw_compact_lines and this function only dresses them — the title, the
   * buttons and the hits go on the shared line *above* the rect, which is
   * why a compact pane needs a row and a column to its left to exist. */
  bool cf = compact_pane(a, leaf);
  if (cf ? (r.w < 3 || !r.h || !r.x || !r.y) : (r.w < 3 || r.h < 3)) return;
  uint16_t ty = cf ? (uint16_t)(r.y - 1) : r.y; /* the row the title rides */
  bool top_outer = !cf || edge_outer(a, r, 't');
  bool focused = leaf == cur(a)->focus;
  bool drop_target = a->drag.kind == DRAG_TITLE && a->drag.target == leaf->id &&
                     a->drag.src != leaf->id;
  color_t fg = drop_target ? DROP_C : (focused ? FRAME_FOCUS : FRAME_IDLE);
  uint16_t attrs = drop_target ? ATTR_BOLD : 0;

  /* While a pane is being dragged, every other pane is somewhere it could be
   * dropped, and a dashed border says so without needing a legend. The pane in
   * your hand keeps a solid one, so the two states are told apart by the frame
   * as well as by the colour — which matters on a terminal whose palette makes
   * the greying subtle. The pane actually under the pointer still takes the
   * drop_target highlight on top of the dashes: these are all targets, that is
   * the one you are on. */
  bool drag_target = a->drag.kind == DRAG_TITLE && a->drag.moved &&
                     a->drag.src != leaf->id && !leaf->floating;
  const char *hbar = drag_target ? "\u2504" : "\u2500";
  const char *vbar = drag_target ? "\u2506" : "\u2502";

  const char *tl = CFG.rounded ? "╭" : "┌", *tr = CFG.rounded ? "╮" : "┐";
  const char *bl = CFG.rounded ? "╰" : "└", *br = CFG.rounded ? "╯" : "┘";

  uint16_t x1 = (uint16_t)(r.x + r.w - 1), y1 = (uint16_t)(r.y + r.h - 1);
  if (!cf) {
    screen_text(s, r.x, r.y, tl, fg, NO_COLOR, attrs);
    screen_text(s, x1, r.y, tr, fg, NO_COLOR, attrs);
    screen_text(s, r.x, y1, bl, fg, NO_COLOR, attrs);
    screen_text(s, x1, y1, br, fg, NO_COLOR, attrs);
    for (uint16_t x = (uint16_t)(r.x + 1); x < x1; x++) {
      screen_text(s, x, r.y, hbar, fg, NO_COLOR, attrs);
      screen_text(s, x, y1, hbar, fg, NO_COLOR, attrs);
    }
    for (uint16_t y = (uint16_t)(r.y + 1); y < y1; y++) {
      screen_text(s, r.x, y, vbar, fg, NO_COLOR, attrs);
      screen_text(s, x1, y, vbar, fg, NO_COLOR, attrs);
    }

    /* The padding ring between the border and the contents, painted blank
     * rather than left alone. A tiled pane sits on a cleared screen, so
     * leaving it unpainted used to look the same by accident — but a float
     * sits on whatever was composited under it, and every unpainted cell lets
     * that show through. Blank-with-no-colour is exactly what screen_clear
     * leaves, so a tiled pane looks as it always did, and with no padding
     * configured the ring is empty and this writes nothing. */
    rect_t c = leaf->content;
    for (uint16_t y = (uint16_t)(r.y + 1); y < y1; y++)
      for (uint16_t x = (uint16_t)(r.x + 1); x < x1; x++) {
        if (x >= c.x && x < c.x + c.w && y >= c.y && y < c.y + c.h) {
          x = (uint16_t)(c.x + c.w - 1); /* jump past the contents */
          continue;
        }
        screen_text(s, x, y, " ", NO_COLOR, NO_COLOR, 0);
      }
  } else if (drag_target || drop_target) {
    /* The dashed drop-candidate border, said on shared lines: each cell of
     * this pane's ring that is still a plain rule goes dashed (in DROP_C for
     * the pane under the pointer). Junctions are left alone — they belong to
     * the neighbours too, and a dashed tee is not a glyph. */
    uint16_t rx0 = (uint16_t)(r.x - 1), rx1 = (uint16_t)(r.x + r.w);
    uint16_t ry0 = ty, ry1 = (uint16_t)(r.y + r.h);
    for (uint16_t x = rx0; x <= rx1; x++) {
      dash_rule(s, x, ry0, fg, attrs);
      dash_rule(s, x, ry1, fg, attrs);
    }
    for (uint16_t y = ry0; y <= ry1; y++) {
      dash_rule(s, rx0, y, fg, attrs);
      dash_rule(s, rx1, y, fg, attrs);
    }
  }

  /* A pane that rang, marked just inside its corner: the same place on every
   * pane, whatever its title is doing. */
  if (CFG.bell_indicator && pane_bell(leaf->pane) && r.w > 4)
    screen_text(s, (uint16_t)(r.x + 1), ty, CFG.bell_mark, BELL_C, NO_COLOR,
                ATTR_BOLD);

  /* The frame's top row is the drag handle, all of it. Its *split* is a handle
   * on the same row, but it is placed at the very end of this function rather
   * than here: the title, the buttons and the scroll indicator all anchor
   * wherever the config puts them, a centred title lands exactly where a
   * centred handle would want to be, and this row's rule is that the title
   * wins. So the handle is put where they are not, once they are all placed.
   *
   * Not when the row is a shared divider (compact, interior top edge): that
   * line is the boundary between this pane and the one above, and its free
   * cells stay the resize handle they are. The pane is still dragged — by
   * its name, which registers its own hit below. */
  if (top_outer) {
    char action[48];
    snprintf(action, sizeof action, "title:%u", leaf->id);
    hit_add(&s->hits, r.x, ty, r.w, 1, action);
  }

  /* No split button. The border *is* the button -- or the middle of it is:
   * clicking a side's handle splits toward that side, which encodes the
   * direction a single glyph never could, and gives every frame its columns
   * back. See split_handle(). */
  uint16_t avail = (uint16_t)(r.w - 2);
  bool has_btn = false;
  uint16_t btn_x = x1;
  /* Where the right-anchored group (buttons, then the scroll indicator) starts,
   * and what the title took. Both are needed at the end of this function to
   * find the top row's free cells; the corner counts as taken, hence x1. */
  uint16_t right_lo = x1;
  bool has_title = false;
  uint16_t title_lo = 0, title_hi = 0;

  /* The frame's own buttons, hard against the right of the top border. Three
   * cells each: a one-cell target is a thing you miss with a mouse, and the
   * spaces double as the gap between them. Budgeted before the scroll
   * indicator, which then places itself to their left — the same right-first
   * rule the tab strip and the status line use. */
  if (CFG.pane_buttons && avail > 10) {
    struct {
      const char *mark;
      const char *verb;
    } btns[] = {
        {CFG.close_mark, "close"},
        {app_pane_zoomed(a, leaf->id) ? CFG.zoom_on_mark : CFG.zoom_mark,
         "zoom"},
        {CFG.min_mark, "minimize"},
    };
    uint16_t bx = (uint16_t)(x1 - 1);
    for (size_t i = 0; i < sizeof btns / sizeof *btns; i++) {
      char cell[24];
      /* One space, not two. The gap between two marks is blank cells plus
       * whatever blank each glyph carries inside its own cell, and that second
       * part is not the same for a low underscore as for a square that fills
       * its box. Two cells made the difference plain; one makes it small, and
       * gives three columns of every frame back at the same time. */
      snprintf(cell, sizeof cell, "%s ", btns[i].mark);
      /* Measured in cells rather than assumed: a mark is yours to choose and
       * may be more than one character. Booking three cells for a
       * two-character mark would draw it over its neighbour and hand the
       * neighbour's hit a cell it does not own. */
      uint16_t mw = cells(btns[i].mark);
      if (!mw) mw = 1;
      uint16_t bw = (uint16_t)(mw + 1);
      if (bx < r.x + 4 + bw) break;
      uint16_t px = (uint16_t)(bx - bw + 1);
      bool hot = ptr_on(a, px, ty, bw, 1);
      screen_text(s, px, ty, cell, hot ? PANE_BTN_HOVER : PANE_BTN, NO_COLOR,
                  hot ? ATTR_BOLD : 0);
      char action[48];
      snprintf(action, sizeof action, "%s:%u", btns[i].verb, leaf->id);
      hit_add(&s->hits, px, ty, bw, 1, action);
      bx = (uint16_t)(px - 1);
      has_btn = true;
      btn_x = px;
      avail = (uint16_t)(avail > bw ? avail - bw : 0);
    }
    /* One blank between the rule and the first button, so the group is not
     * welded to the frame the way a title without its space would be. */
    if (has_btn && btn_x > (uint16_t)(r.x + 1)) {
      screen_text(s, (uint16_t)(btn_x - 1), ty, " ", PANE_BTN, NO_COLOR, 0);
      /* Claimed, the way the name and a dead pane's status claim theirs: the
       * armed split guide repaints every top-row cell nobody owns as heavy
       * rule, and this blank used to be one of them -- so hovering the row
       * welded a stray ━ onto the minimise button, which read as a second
       * mark beside it. Nothing clicks it. */
      char gap[48];
      snprintf(gap, sizeof gap, "panebtngap:%u", leaf->id);
      hit_add(&s->hits, (uint16_t)(btn_x - 1), ty, 1, 1, gap);
      btn_x = (uint16_t)(btn_x - 1);
      avail = (uint16_t)(avail > 1 ? avail - 1 : 0);
    }
    if (has_btn) right_lo = btn_x;
  }

  /* Each side twice over: `brim:` is the whole of it, which arms the guide on
   * hover and does nothing at all on a click, and the handle on top of it is
   * what splits. Registered in that order so the handle wins its own cells.
   *
   * The rim is a target rather than nothing so that hovering anywhere on an
   * edge can still show you where the button is. Take it away and the handle
   * becomes a thing you have to already know about. */
  if (!cf) {
    char action[48];
    snprintf(action, sizeof action, "brim:%u:l", leaf->id);
    hit_add(&s->hits, r.x, (uint16_t)(r.y + 1), 1, (uint16_t)(r.h - 2), action);
    snprintf(action, sizeof action, "brim:%u:r", leaf->id);
    hit_add(&s->hits, x1, (uint16_t)(r.y + 1), 1, (uint16_t)(r.h - 2), action);
    snprintf(action, sizeof action, "brim:%u:b", leaf->id);
    hit_add(&s->hits, r.x, y1, r.w, 1, action);
    for (const char *side = "lrb"; *side; side++) {
      rect_t h;
      if (!split_handle(leaf, *side, false, &h)) continue;
      split_handle_action(leaf, *side, action, sizeof action);
      hit_add(&s->hits, h.x, h.y, h.w, h.h, action);
    }
  } else {
    /* Only the outer frame keeps the border verbs. An interior side is a
     * shared divider: its whole length is already the resize handle the gap
     * used to be, and a one-cell line cannot honestly hold two verbs — the
     * keyboard still splits anything. */
    char action[48];
    uint16_t xl = (uint16_t)(r.x - 1), xr = (uint16_t)(r.x + r.w);
    uint16_t yb = (uint16_t)(r.y + r.h);
    if (edge_outer(a, r, 'l')) {
      snprintf(action, sizeof action, "brim:%u:l", leaf->id);
      hit_add(&s->hits, xl, r.y, 1, r.h, action);
    }
    if (edge_outer(a, r, 'r')) {
      snprintf(action, sizeof action, "brim:%u:r", leaf->id);
      hit_add(&s->hits, xr, r.y, 1, r.h, action);
    }
    if (edge_outer(a, r, 'b')) {
      snprintf(action, sizeof action, "brim:%u:b", leaf->id);
      hit_add(&s->hits, r.x, yb, r.w, 1, action);
    }
    for (const char *side = "lrb"; *side; side++) {
      rect_t h;
      if (!edge_outer(a, r, *side)) continue;
      if (!split_handle(leaf, *side, true, &h)) continue;
      split_handle_action(leaf, *side, action, sizeof action);
      hit_add(&s->hits, h.x, h.y, h.w, h.h, action);
    }
  }

  /* A compact pane's status rides its bottom content row and must go over
   * the composed contents, so draw_cb calls it after the pane does. */
  if (!cf) draw_pane_status(a, s, leaf, fg, focused);

  /* Scroll position, when there is one: compact, right-aligned, and clickable
   * to get back to the bottom. Budgeted after the button and before the title,
   * because a title is the thing you can most afford to lose. */
  if (pane_scrolled(leaf->pane) && avail >= 8) {
    uint32_t above = 0, total = 0;
    pane_scroll_pos(leaf->pane, &above, &total);
    /* A space between the arrow and the count. U+25B2 is drawn wide enough in
     * plenty of fonts to touch whatever follows it, and "▲12" then reads as
     * one smudged token rather than an arrow and a number. */
    char num[16];
    int nd = snprintf(num, sizeof num, "%u", total > above ? total - above : 0);
    if (nd < 0) nd = 0;
    char ind[24];
    snprintf(ind, sizeof ind, " \u25b2 %s ", num);
    /* Counted in cells, not bytes: the arrow is three bytes and one column,
     * and measuring it with strlen reserved two columns that were never used. */
    uint16_t iw = (uint16_t)(nd + 4); /* space, arrow, space, digits, space */
    if (iw + 2 < avail) {
      uint16_t ix = (uint16_t)((has_btn ? btn_x : x1) - iw);
      uint16_t drawn =
          screen_text(s, ix, ty, ind, SCROLL_FG, SCROLL_BG, ATTR_BOLD);
      char action[48];
      snprintf(action, sizeof action, "scrollbottom:%u", leaf->id);
      hit_add(&s->hits, ix, ty, drawn, 1, action);
      right_lo = ix;
      avail = (uint16_t)(avail - iw);
    }
  }

  const char *title = pane_title(leaf->pane);
  bool naming = a->renaming == RENAME_PANE && a->rename_id == leaf->id;
  bool tagging = a->renaming == RENAME_PURPOSE && a->rename_id == leaf->id;
  bool editing = naming || tagging;
  if ((editing || (title && *title)) && avail >= 3) {
    char buf[320]; /* a full-length name, plus the caret and its spaces */
    /* The purpose editor says which label it is: typed into the same cell as a
     * rename, an unlabelled caret would leave you guessing which one you are
     * changing -- and the two are edited from keys one shift apart. */
    int len =
        tagging ? snprintf(buf, sizeof buf, " purpose %s\u2588 ", a->rename_buf)
        : naming ? snprintf(buf, sizeof buf, " %s\u2588 ", a->rename_buf)
                 : snprintf(buf, sizeof buf, " %s ", title);
    /* snprintf reports what it *would* have written; clamp to what it did, or
     * the scroll below would move bytes that are not there. */
    if (len < 0) len = 0;
    if ((size_t)len >= sizeof buf) len = (int)strlen(buf);
    if (len > (int)avail) {
      if (editing) {
        /* Scroll the head off, not the tail: the cursor is the one thing that
         * must stay on screen while typing. Whole characters only. */
        size_t off = (size_t)(len - (int)avail);
        while (off < (size_t)len && ((unsigned char)buf[off] & 0xC0) == 0x80)
          off++;
        memmove(buf, buf + off, (size_t)len - off + 1);
        len = (int)((size_t)len - off);
      } else {
        /* Columns and whole characters, like the scroll above: `avail` is a
         * width and `buf` is bytes, so cutting one at the other put a NUL
         * inside a UTF-8 sequence. Any title not written in Latin came out
         * ending in a replacement glyph -- and cut to a third of the room it
         * had, since three bytes of it were being counted as three columns. */
        while (buf[0] && cells(buf) > avail) {
          size_t l = strlen(buf);
          do l--;
          while (l && (buf[l] & 0xc0) == 0x80);
          buf[l] = 0;
        }
        len = (int)strlen(buf);
      }
    }
    /* The inset is an edge offset, so it applies to whichever edge the title
     * is anchored to and means nothing in the middle. */
    uint16_t inset = CFG.title_inset < avail ? CFG.title_inset : 0;
    /* Placed by what it will *occupy*, which is columns: aligning by the byte
     * count pushed a wide-character title off its edge, and `avail - len`
     * with len counted in bytes went negative -- on an unsigned column, the
     * far side of the screen. */
    uint16_t tw = cells(buf);
    if (tw > avail) tw = avail;
    uint16_t tx = (uint16_t)(r.x + 1 + inset);
    if (CFG.title_align == ALIGN_CENTER)
      tx = (uint16_t)(r.x + 1 + (avail - tw) / 2);
    else if (CFG.title_align == ALIGN_RIGHT)
      tx = (uint16_t)(r.x + 1 + avail - tw - inset);
    /* An editor announces itself: the name sits in the button colours while it
     * is being typed, so a half-finished rename can never be mistaken for what
     * the pane is actually called. */
    uint16_t drawn = screen_text(
        s, tx, ty, buf,
        editing ? RENAME_FG : (focused ? TITLE_FOCUS : TITLE_IDLE),
        editing ? RENAME_BG : NO_COLOR, editing || focused ? ATTR_BOLD : 0);

    /* The title names the pane; it is not an edge. It carves its own cells out
     * of the top row's handle so that resting there arms no split guide and
     * clicking there splits nothing, which leaves the gesture free for a
     * double-click rename — otherwise a rename would split twice on its way.
     * Dragging still moves the pane: that reads as grabbing it by its name.
     *
     * Registered last, because hit_test() scans backwards and the title is
     * painted last too. Hit-testing therefore agrees with what is on screen,
     * and the width comes from screen_text() so a title of wide characters
     * claims the cells it actually drew. */
    if (drawn) {
      char action[48];
      snprintf(action, sizeof action, "panetitle:%u", leaf->id);
      hit_add(&s->hits, tx, ty, drawn, 1, action);
      has_title = true;
      title_lo = tx;
      title_hi = (uint16_t)(tx + drawn - 1);
    }
  }

  /* The top row's split handle, last of all, in whatever the row has left.
   *
   * The other three sides put it in the middle, which is where a person looks
   * for it. This row cannot promise that: the buttons own its right, and a
   * centred title -- the default -- owns exactly the cells the middle would
   * want. The title winning is the rule (see above: that is what keeps a
   * double-click rename from splitting twice on its way), so the handle takes
   * the widest run the row still owns and, between equals, the one nearest the
   * middle. A row with nothing left offers no upward split, and its other three
   * edges are unaffected. */
  if (top_outer) {
    uint16_t lo = (uint16_t)(r.x + 1);
    if (CFG.bell_indicator && pane_bell(leaf->pane) && r.w > 4) lo++;
    struct run {
      uint16_t lo, hi;
    } runs[2];
    size_t nruns = 0;
    if (has_title) {
      if (title_lo > lo)
        runs[nruns++] = (struct run){lo, (uint16_t)(title_lo - 1)};
      if ((uint16_t)(title_hi + 1) < right_lo)
        runs[nruns++] =
            (struct run){(uint16_t)(title_hi + 1), (uint16_t)(right_lo - 1)};
    } else if (lo < right_lo) {
      runs[nruns++] = (struct run){lo, (uint16_t)(right_lo - 1)};
    }

    /* As near the middle of the row as the row allows.
     *
     * Centred in the widest *run* was the first rule and it looked arbitrary,
     * because it is: with a centred title the row leaves two runs of nearly the
     * same size, one of them a cell longer for reasons no one can see, and the
     * handle floated off into the middle of whichever won. Aiming at the row's
     * middle and sliding into the run instead means the handle hugs whatever is
     * in the way -- so it sits against the title, where the eye already is,
     * rather than halfway to the corner. With nothing in the way it is simply
     * centred, which is the same rule the other three sides follow. */
    uint16_t mid = (uint16_t)(r.x + r.w / 2);
    uint16_t cap = split_handle_len((uint16_t)(r.w - 2));
    bool found = false;
    uint16_t best_x = 0, best_w = 0, best_dist = 0;
    for (size_t i = 0; i < nruns; i++) {
      if (runs[i].hi < runs[i].lo) continue;
      uint16_t len = (uint16_t)(runs[i].hi - runs[i].lo + 1);
      if (len < 3) continue;
      uint16_t want = cap > len ? len : cap;
      uint16_t last = (uint16_t)(runs[i].hi - want + 1);
      uint16_t start = mid > want / 2 ? (uint16_t)(mid - want / 2) : runs[i].lo;
      if (start < runs[i].lo) start = runs[i].lo;
      if (start > last) start = last;
      uint16_t c = (uint16_t)(start + want / 2);
      uint16_t dist = (uint16_t)(c > mid ? c - mid : mid - c);
      /* Nearest wins; a tie goes to the longer handle, which can only happen
       * when one run is too short to hold a full one. */
      if (!found || dist < best_dist || (dist == best_dist && want > best_w)) {
        found = true;
        best_x = start;
        best_w = want;
        best_dist = dist;
      }
    }
    if (found) {
      char action[48];
      split_handle_action(leaf, 't', action, sizeof action);
      hit_add(&s->hits, best_x, ty, best_w, 1, action);
    }
  }
}

struct draw {
  app_t *a;
  screen_t *s;
};

/* Defined with the other shader passes below, because it is one. A collapsed
 * row needs it here: the row is chrome, and it is the only thing a flattened
 * tab draws of a pane. */
static void shade_chrome(app_t *a, screen_t *s, node_t *n, rect_t r,
                         const rect_t *hole);

/* A collapsed subtree: one row, the title of the pane it stands for, and a hit
 * that focuses it — which expands it on the next layout pass, because the
 * expanded child is simply the one holding focus. */
static void draw_collapsed(app_t *a, screen_t *s, node_t *n) {
  node_t *leaf = first_leaf_of(n);
  if (!leaf) return;
  rect_t r = n->rect;
  if (r.w < 4) return;

  const char *title = pane_title(leaf->pane);
  const char *status = pane_status(leaf->pane);
  /* A pane that is not live says so here, in place of whatever its program
   * last asked us to show — which is stale by definition once the program is
   * gone or was never started.
   *
   * This row is the only thing a flattened tab draws of a pane, and the
   * *content* shader pass deliberately never reaches it: those colour
   * contents, and a header is chrome (D13). So the states that get a colour
   * everywhere else have to be carried by the words here, in the same order
   * the status line ranks them. Without this, collapsing a tab hides exactly
   * the facts the colour exists to show. A `where="chrome"` chain does reach
   * this row — it is a frame — but that is a thing you may have asked for,
   * not something the words can rely on. */
  bool dead = !pane_alive(leaf->pane) && !pane_suspended(leaf->pane);
  char words[64];
  if (dead) {
    exit_words(leaf->pane, words, sizeof words);
    status = words;
  } else if (pane_suspended(leaf->pane)) {
    status = "not started";
  } else if (pane_scrolled(leaf->pane)) {
    uint32_t above = 0, total = 0;
    pane_scroll_pos(leaf->pane, &above, &total);
    snprintf(words, sizeof words, "\u25b2 %u",
             total > above ? total - above : 0);
    status = words;
  }
  char line[256];
  /* A space on each side, always. A title welded to the rule beside it reads
   * as one longer word, and the rule is not part of the name. */
  snprintf(line, sizeof line, " %s%s%s ", title && *title ? title : "pane",
           status && *status ? " · " : "", status && *status ? status : "");

  /* Once a tab is a list, its rows are what you are picking from, and a row
   * under the pointer should say so. Immediate rather than on dwell: this is
   * feedback about where the pointer *is*, not an action being armed, and a
   * list you are scanning should track the mouse continuously — the dwell that
   * stops a guide from flashing would only make this feel broken.
   *
   * Tested against the rect registered as the hit two lines below, so the row
   * that lights up and the row that would be clicked are the same row by
   * construction. A drag already owns the pointer and says nothing here. */
  bool hot = ptr_on(a, r.x, r.y, r.w, 1);

  /* Foreground only. A filled bar is louder than the thing it is telling you,
   * and this row has to sit in a list of its own kind without shouting. */
  color_t rule = hot ? HEADER_HOVER : HEADER;
  color_t label = hot ? HEADER_HOVER_TITLE : (dead ? DEAD_C : HEADER);

  /* A collapsed pane draws the top edge of a pane, corners and all. It is not
   * decoration: this row *is* a pane, closed — so a stack of them reads as a
   * stack of panes rather than as a list of labels that happen to be above
   * one. The open pane below wears the same corners. */
  const char *tl = CFG.rounded ? "╭" : "┌", *tr = CFG.rounded ? "╮" : "┐";
  uint16_t x1 = (uint16_t)(r.x + r.w - 1);
  for (uint16_t x = r.x; x <= x1; x++)
    screen_text(s, x, r.y, "─", rule, NO_COLOR, 0);
  screen_text(s, r.x, r.y, tl, rule, NO_COLOR, 0);
  screen_text(s, x1, r.y, tr, rule, NO_COLOR, 0);

  /* Just inside the corner, where it is in the same place on every pane
   * whatever its title is doing. */
  if (CFG.bell_indicator && pane_bell(leaf->pane) && r.w > 4)
    screen_text(s, (uint16_t)(r.x + 1), r.y, CFG.bell_mark, BELL_C, NO_COLOR,
                ATTR_BOLD);

  uint16_t tx = (uint16_t)(r.x + 1 + CFG.title_inset);
  if (tx < x1) {
    uint16_t room = (uint16_t)(x1 - tx); /* never over the closing corner */
    /* Columns and whole characters, not bytes: `room` is a width, and cutting
     * a byte array at it put the NUL inside a UTF-8 sequence -- a title in any
     * non-Latin script came out ending in a replacement glyph, and was cut to
     * a third of the room it had. The same cut the tab strip uses. */
    while (line[0] && cells(line) > room) {
      size_t len = strlen(line);
      do len--;
      while (len && (line[len] & 0xc0) == 0x80);
      line[len] = 0;
    }
    screen_text(s, tx, r.y, line, label, NO_COLOR, hot ? ATTR_BOLD : 0);
  }

  char action[48];
  snprintf(action, sizeof action, "focus:%u", leaf->id);
  hit_add(&s->hits, r.x, r.y, r.w, 1, action);

  /* Last, so the pass sees the finished row: rule, bell, title and all. The
   * state comes from the leaf this row stands for, not from the node that
   * happens to own the rect — a collapsed subtree is drawn as its first pane
   * and should be coloured as that pane. */
  shade_chrome(a, s, leaf, r, NULL);
}

/* ---- shaders ------------------------------------------------------------ */

/* A chain the program in the pane asked for, in the config's own syntax so that
 * what you prototype is what you can paste (D13, revisited). Replaces that
 * chain: empty text clears it, which is how a program puts a pane back.
 *
 * Refused, with a reason, when `in_band_shaders` is off -- a program restyling
 * itself by accident is exactly what that decision was about, and the answer is
 * a line of config rather than a rule nobody can lift. */
/* A preset file, applied to this pane: both chains at once, routed by each entry's
 * own `where=`. The session reads the file, because the session has the parser --
 * a program that wants to prototype should not have to reimplement KDL, and a
 * second reader of the format would be a second answer about what a file says.
 *
 * Gated like setting a chain by hand, and for the same reason: this is the program
 * in the pane restyling the pane. Relative paths resolve against the *session's*
 * working directory, which is why `contrib/shader-repl` sends an absolute one --
 * the pane's own cwd is the pane's business and the session cannot see it. */
bool app_load_pane_shaders(app_t *a, uint32_t pane_id, const char *path,
                           size_t *nchrome, size_t *ncontent, char *err,
                           size_t errcap) {
  if (nchrome) *nchrome = 0;
  if (ncontent) *ncontent = 0;
  if (err && errcap) err[0] = 0;
  if (!CFG.in_band_shaders) {
    if (err && errcap) snprintf(err, errcap, "in_band_shaders is off");
    return false;
  }
  node_t *n = pane_by_id(a, pane_id ? pane_id : app_focused_pane_id(a));
  if (!n) {
    if (err && errcap) snprintf(err, errcap, "no such pane");
    return false;
  }
  if (!path || !path[0]) {
    if (err && errcap) snprintf(err, errcap, "no path");
    return false;
  }

  /* Both chains built beside the live ones and swapped in together, so a file
   * that turns out to be unreadable half way through leaves the pane as it was
   * rather than wearing the half that parsed. */
  inband_chain_t con = {0}, chr = {0};
  expr_prog_t *exprs[SHADE_MAX * 2];
  size_t nexprs = 0;
  size_t got =
      config_parse_chain_file(path, CFG.frame_focus, con.sh, &con.n, chr.sh,
                              &chr.n, exprs, &nexprs, err, errcap);
  if (!got) {
    for (size_t i = 0; i < nexprs; i++) expr_free(exprs[i]);
    if (err && errcap && !err[0]) snprintf(err, errcap, "nothing in it to run");
    return false;
  }

  /* The programs belong to whichever chain holds the shader that points at one.
   * Walking the two chains rather than trusting the order they came back in: a
   * chain that frees a program another chain is still using is the one bug in
   * this that would not show up until the next repaint. */
  for (size_t i = 0; i < nexprs; i++) {
    bool mine = false;
    for (size_t j = 0; j < chr.n && !mine; j++)
      if (chr.sh[j].amount_expr == exprs[i]) {
        chr.exprs[chr.nexprs++] = exprs[i];
        mine = true;
      }
    for (size_t j = 0; j < con.n && !mine; j++)
      if (con.sh[j].amount_expr == exprs[i]) {
        con.exprs[con.nexprs++] = exprs[i];
        mine = true;
      }
    if (!mine) expr_free(exprs[i]); /* its entry was dropped */
  }

  chain_clear(&n->chrome_chain);
  chain_clear(&n->content_chain);
  n->chrome_chain = chr;
  n->content_chain = con;
  pane_touch(n->pane);
  if (nchrome) *nchrome = chr.n;
  if (ncontent) *ncontent = con.n;
  return true;
}

/* Everything this pane painted on itself, gone: both chains at once.
 *
 * Not gated on `in_band_shaders`, unlike setting one. A chain can outlive the
 * consent that allowed it -- set it, then turn the setting off, and the paint is
 * still there -- so the way out must not be the thing the setting controls. It is
 * also the operator's answer to a pane that has made itself unreadable, and an
 * answer you have to edit a config to reach is not one.
 *
 * Says nothing about the config's own chains or the session's policy passes:
 * those are not this pane's doing and are derived every frame anyway. */
bool app_clear_pane_shaders(app_t *a, uint32_t pane_id) {
  node_t *n = pane_by_id(a, pane_id ? pane_id : app_focused_pane_id(a));
  if (!n) return false;
  bool had = n->content_chain.n || n->chrome_chain.n;
  chain_clear(&n->content_chain);
  chain_clear(&n->chrome_chain);
  if (had) pane_touch(n->pane);
  return had;
}

bool app_set_pane_shaders(app_t *a, uint32_t pane_id, bool default_chrome,
                          const char *text, size_t *nchrome, size_t *ncontent,
                          char *err, size_t errcap) {
  if (nchrome) *nchrome = 0;
  if (ncontent) *ncontent = 0;
  if (err && errcap) err[0] = 0;
  if (!CFG.in_band_shaders) {
    if (err && errcap) snprintf(err, errcap, "in_band_shaders is off");
    return false;
  }
  node_t *n = pane_by_id(a, pane_id);
  if (!n) {
    if (err && errcap) snprintf(err, errcap, "no such pane");
    return false;
  }

  /* Both chains, because the text is a *document*: `where=` inside it decides
   * where each pass goes, exactly as it does in the config file this syntax comes
   * from, and `default_chrome` is only what a pass that keeps quiet means. An
   * earlier version refused an entry that named the other rect, which made the
   * prompt's mode a rule rather than a default -- and made a two-rect block, the
   * thing `:paste` prints, impossible to paste back.
   *
   * Parsed beside the live chains and swapped in together, so text that turns out
   * to be unreadable leaves the pane as it was rather than half-restyled. */
  inband_chain_t con = {0}, chr = {0};
  expr_prog_t *exprs[SHADE_MAX * 2];
  size_t nexprs = 0;
  config_parse_chain_doc(text, CFG.frame_focus, default_chrome, con.sh, &con.n,
                         chr.sh, &chr.n, exprs, &nexprs, err, errcap);
  if (err && errcap && err[0]) {
    for (size_t i = 0; i < nexprs; i++) expr_free(exprs[i]);
    return false;
  }

  /* Each program to the chain whose shader points at it. Walked rather than
   * assumed: freeing one that the other chain still uses is the bug here that
   * would not show up until the next repaint. */
  for (size_t i = 0; i < nexprs; i++) {
    bool mine = false;
    for (size_t j = 0; j < chr.n && !mine; j++)
      if (chr.sh[j].amount_expr == exprs[i]) {
        chr.exprs[chr.nexprs++] = exprs[i];
        mine = true;
      }
    for (size_t j = 0; j < con.n && !mine; j++)
      if (con.sh[j].amount_expr == exprs[i]) {
        con.exprs[con.nexprs++] = exprs[i];
        mine = true;
      }
    if (!mine) expr_free(exprs[i]);
  }

  chain_clear(&n->chrome_chain);
  chain_clear(&n->content_chain);
  n->chrome_chain = chr;
  n->content_chain = con;
  pane_touch(n->pane);
  if (nchrome) *nchrome = chr.n;
  if (ncontent) *ncontent = con.n;
  return true;
}

/* The session's opinion about this pane at this moment, as a shader.
 *
 * Derived every frame rather than attached and remembered. Focus and drags
 * move through too many paths — hover, click, the finder, a close, a layout —
 * to keep an attachment in sync with, and a pane left grey by the one path
 * that forgot to clear it is a bug that only shows up in front of someone.
 * The rect and the collapsed flag are recomputed every pass for exactly this
 * reason; this is the same rule applied to colour. */
/* Which state this pane is in, or PSTATE_COUNT for none.
 *
 * A pane is usually in several at once, so the order here is the answer: the
 * first that matches wins and the rest are not asked. It runs from the most
 * transient and deliberate to the most ambient, because a pane you are holding
 * should not be recoloured by anything, a mode the whole screen is in outranks
 * a hint about one pane, and "not focused" is the weakest thing that can be
 * true of a pane. */
static pane_state_t pane_state_of(app_t *a, node_t *n) {
  /* Only once the pointer has actually moved: a press that turns out to be a
   * click would otherwise flash the whole session on its way to nothing. */
  if (a->drag.kind == DRAG_TITLE && a->drag.moved) {
    if (n->id == a->drag.src) return PSTATE_DRAGGING;
    /* drop_hover is the swap's promise — the whole pane trades places. A
     * pointer in one of its drop *zones* promises something narrower, and
     * the zone's own fill says it; the pane stays an ordinary candidate so
     * the two promises cannot show at once. */
    if (n->id == a->drag.target && !a->drag.drop_side) return PSTATE_DROP_HOVER;
    return PSTATE_DROP_TARGET;
  }
  if (!pane_alive(n->pane) && !pane_suspended(n->pane)) return PSTATE_DEAD;
  if (pane_suspended(n->pane)) return PSTATE_SUSPENDED;
  /* A rung pane outranks a scrolled or unfocused one, and *replaces* it rather
   * than stacking with it: states do not stack (D13), and of the things true
   * of a pane that rang while you were elsewhere, the ringing is the one you
   * needed telling. The focused pane never reaches here with a bell — looking
   * at it answers the bell before anything is drawn. */
  if (pane_bell(n->pane)) return PSTATE_BELL;
  if (pane_scrolled(n->pane)) return PSTATE_SCROLLED;
  /* Above `unfocused`, deliberately: a float is never dimmed by
   * dim_unfocused. The thing on top of the stack reading at full strength is
   * what keeps it lifted off the page — the same reason `dragging` keeps no
   * default — and the frame colour still tells focus. Ships no chain; the
   * shadow does the telling apart. */
  if (n->floating) return PSTATE_FLOATING;
  if (n != cur(a)->focus) return PSTATE_UNFOCUSED;
  return PSTATE_COUNT;
}

/* ...and when it last became that, which is the part a frame cannot tell you.
 * Stamped here, in the one place that decides the state, so `since` cannot end
 * up describing a state the pane is no longer in. Idempotent within a frame:
 * the content pass and the chrome pass both ask, and the second sees no
 * change. */
static pane_state_t pane_state(app_t *a, node_t *n) {
  pane_state_t st = pane_state_of(a, n);
  if (st != n->last_state || !n->state_since) {
    n->last_state = st;
    n->state_since = now_ms_();
  }
  return st;
}

static size_t policy_shaders(app_t *a, node_t *n, shader_t *out, size_t cap) {
  pane_state_t st = pane_state(a, n);
  if (st >= PSTATE_COUNT) return 0;
  size_t k = CFG.state_n[st];
  if (k > cap) k = cap;
  for (size_t i = 0; i < k; i++) out[i] = CFG.state_shaders[st][i];
  return k;
}

static size_t chrome_policy_shaders(app_t *a, node_t *n, shader_t *out,
                                    size_t cap) {
  pane_state_t st = pane_state(a, n);
  if (st >= PSTATE_COUNT) return 0;
  size_t k = CFG.chrome_state_n[st];
  if (k > cap) k = cap;
  for (size_t i = 0; i < k; i++) out[i] = CFG.chrome_state_shaders[st][i];
  return k;
}

/* Does anything in this chain read the clock? If so the session has to keep
 * painting on its own, because the thing that will change next is the time.
 * Asked of the chain that was actually applied rather than of the config: a
 * pulse hung off `dead` costs a frame clock while a pane is dead and nothing
 * for the rest of the session. */
static void note_animation(app_t *a, const shader_t *chain, size_t n) {
  for (size_t i = 0; i < n; i++)
    if (chain[i].amount_expr &&
        (expr_deps(chain[i].amount_expr) & EXPR_DEP_TIME)) {
      a->animating = true;
      return;
    }
}

/* Scrollback as the viewport sees it, for content and chrome passes alike, so
 * an expression can say "there is more this way": lines hidden above the top
 * edge, and below the bottom. `total` from pane_scroll_pos is already the
 * scrollable overhang (history minus the viewport), so the split needs no
 * geometry of its own. */
static void ctx_scroll(shade_ctx_t *base, const node_t *n) {
  if (!n->pane) return;
  uint32_t off = 0, total = 0;
  pane_scroll_pos(n->pane, &off, &total);
  base->above = off;
  base->below = total > off ? total - off : 0;
}

/* A pane with nothing to apply costs nothing: no context is built and no cell
 * is visited, so an unshaded session emits the same bytes it did before. */
static void shade_leaf(app_t *a, screen_t *s, node_t *n) {
  shader_t chain[SHADE_CHAIN_MAX];
  size_t nc = 0;

  /* Configured first, then this pane's own, then policy last: what you asked
   * every pane to look like, adjusted for this pane, and only then the
   * session's opinion about this moment — which has to be able to grey out
   * whatever the other two produced. */
  for (size_t i = 0; i < CFG.nshaders && nc < SHADE_CHAIN_MAX; i++)
    chain[nc++] = CFG.shaders[i];
  for (size_t i = 0; i < n->content_chain.n && nc < SHADE_CHAIN_MAX; i++)
    chain[nc++] = n->content_chain.sh[i];
  nc += policy_shaders(a, n, &chain[nc], SHADE_CHAIN_MAX - nc);

  if (!nc) return;
  bool focused = n == cur(a)->focus;
  /* After policy_shaders, which is what stamps the transition. */
  int64_t now = now_ms_();
  shade_ctx_t base = {
      .now_ms = now,
      .state_ms = n->state_since ? now - n->state_since : 0,
      .focused = focused,
      .default_fg = CFG.default_fg,
      .default_bg = CFG.default_bg,
  };
  ctx_scroll(&base, n);
  /* The screen's cursor belongs to whichever pane is focused, so it is only
   * this pane's cursor when this pane is the focused one. Handing it to any
   * other pane would have its spotlight chasing a cursor somewhere else. */
  if (focused && s->cursor_visible && s->cursor_x >= n->content.x &&
      s->cursor_y >= n->content.y) {
    base.has_cursor = true;
    base.cursor_x = (uint16_t)(s->cursor_x - n->content.x);
    base.cursor_y = (uint16_t)(s->cursor_y - n->content.y);
  }
  note_animation(a, chain, nc);
  shade_apply(s, chain, nc, n->content, NULL, &base);
}

/* Chrome: a pass over `r`, skipping `hole` (the contents, when the thing being
 * drawn has any). One pass over the whole frame rather than one per side, so
 * that an effect can travel round it — four passes would each count from zero
 * and a sweep would restart at every corner.
 *
 * The rect is passed in rather than taken from the node because the two things
 * that wear chrome are not the same shape: an open pane is its rect minus its
 * contents, and a collapsed pane is one row that is chrome all the way through
 * — its `content` is the size the program inside still believes it has, which
 * is somewhere else entirely, and punching that out of the row would remove
 * cells the row does not even overlap. `n` is only asked which state it is in,
 * so a collapsed row is coloured by the pane it stands for.
 *
 * No cursor. The cursor is in the contents by construction, so a frame pass
 * carrying one would hand an effect a position outside its own rect; `cursor`
 * reads 0 here, which is the truth about a frame. */
static void shade_chrome(app_t *a, screen_t *s, node_t *n, rect_t r,
                         const rect_t *hole) {
  shader_t chain[SHADE_CHAIN_MAX];
  size_t nc = 0;

  /* Configured, then this pane's own, then policy -- the same order the
   * contents use, and for the same reason: the session's opinion about this
   * moment has to be able to grey out whatever the other two produced. */
  for (size_t i = 0; i < CFG.nchrome_shaders && nc < SHADE_CHAIN_MAX; i++)
    chain[nc++] = CFG.chrome_shaders[i];
  for (size_t i = 0; i < n->chrome_chain.n && nc < SHADE_CHAIN_MAX; i++)
    chain[nc++] = n->chrome_chain.sh[i];
  nc += chrome_policy_shaders(a, n, &chain[nc], SHADE_CHAIN_MAX - nc);
  if (!nc) return;

  int64_t now = now_ms_();
  shade_ctx_t base = {
      .now_ms = now,
      .state_ms = n->state_since ? now - n->state_since : 0,
      .focused = n == cur(a)->focus,
      .default_fg = CFG.default_fg,
      .default_bg = CFG.default_bg,
  };
  ctx_scroll(&base, n);
  note_animation(a, chain, nc);
  shade_apply(s, chain, nc, r, hole, &base);
}

/* Drawn after the panes, so the corner's hit is registered after the two gap
 * hits it sits on and wins those cells: the cross is one target, not the
 * overlap of two. */
void draw_corners(app_t *a, screen_t *s) {
  for (size_t i = 0; i < a->ncorners; i++) {
    corner_t *c = &a->corners[i];
    char action[48];
    snprintf(action, sizeof action, "corner:%zu", i);
    hit_add(&s->hits, c->r.x, c->r.y, c->r.w, c->r.h, action);

    bool active = a->drag.kind == DRAG_EDGE && (a->drag.c_nh || a->drag.c_nv) &&
                  a->drag.c_nh && c->nh && a->drag.c_h[0] == c->h_id[0] &&
                  a->drag.c_hedge[0] == c->h_edge[0] &&
                  a->drag.c_v[0] == c->v_id[0];
    /* (C) The mark appears the moment the pointer is on it, before the dwell
     * that arms the two boundaries. A crossing is two cells wide and gives no
     * other sign it is anything: something has to say it is there, and the
     * ghost costs nothing if you were only passing through. */
    bool over =
        a->drag.kind == DRAG_NONE && ptr_on(a, c->r.x, c->r.y, c->r.w, c->r.h);
    if (!active && !over) continue;
    bool armed = active || now_ms_() - a->ptr_still_since >= CFG.hover_delay_ms;
    for (uint16_t x = c->r.x; x < c->r.x + c->r.w; x++)
      screen_text(s, x, c->r.y,
                  armed ? (active ? "\u256c" : "\u253c") : "\u253c", RESIZE_C,
                  NO_COLOR, active ? ATTR_BOLD : 0);
  }
}

void draw_node(app_t *a, screen_t *s, node_t *n);

static void draw_cb(node_t *n, void *ud) {
  struct draw *d = ud;
  char action[48];

  /* Painted in order, so the hit list resolves last-painted-wins: the frame
   * focuses, the content forwards the mouse, the button splits. */
  snprintf(action, sizeof action, "focus:%u", n->id);
  hit_add(&d->s->hits, n->rect.x, n->rect.y, n->rect.w, n->rect.h, action);

  snprintf(action, sizeof action, "pane:%u", n->id);
  hit_add(&d->s->hits, n->content.x, n->content.y, n->content.w, n->content.h,
          action);

  draw_frame(d->a, d->s, n);
  if (pane_suspended(n->pane)) {
    /* Falls through to the shader pass rather than returning: a pane that has
     * not started is a state you can want to colour, and its label is the only
     * content it has. */
    /* Nothing has ever composed into this content rect, so paint it blank
     * first — for the same reason draw_frame paints the padding ring: a
     * floating suspended pane must not show what is under it. */
    for (uint16_t y = n->content.y; y < n->content.y + n->content.h; y++)
      for (uint16_t x = n->content.x; x < n->content.x + n->content.w; x++)
        screen_text(d->s, x, y, " ", NO_COLOR, NO_COLOR, 0);
    /* The pane exists, is laid out, and has run nothing. Say what it would. */
    const char *label = pane_label(n->pane);
    char line[256];
    snprintf(line, sizeof line, "press a key to run: %s",
             label && *label ? label : "shell");
    /* Truncate rather than vanish: a hint that only appears on wide panes is
     * worse than a clipped one, and the pane may be narrow precisely because
     * there are twelve of them. */
    size_t w = strlen(line);
    if (w > n->content.w) {
      w = n->content.w;
      if (w > 1) {
        line[w - 1] = 0;
        line[w - 2] =
            0xe2; /* fall back to a plain dot rather than a cut UTF-8 */
        line[w - 2] = '.';
      } else {
        line[w] = 0;
      }
    }
    screen_text(d->s, (uint16_t)(n->content.x + (n->content.w - w) / 2),
                (uint16_t)(n->content.y + n->content.h / 2), line, TITLE_IDLE,
                NO_COLOR, 0);
  } else {
    pane_compose(n->pane, d->s, n->content.x, n->content.y,
                 n == cur(d->a)->focus);
  }
  /* Between the contents and the chrome that goes over them: the frame was
   * painted before this and lies outside the content rect, and the split guide
   * is painted after, so it stays legible on top of a shaded pane.
   *
   * The chrome pass runs here too, and for the same reason: the frame it
   * recolours is already painted, and the guide, the resize hints and the
   * corners are painted after it and stay in their own colours. An affordance
   * is not decoration and must not be dimmed along with the thing it is
   * offered on. */
  shade_leaf(d->a, d->s, n);
  /* Search match highlights, after the shader pass rather than before it: a
   * match is on screen because it was searched for, so it wants to be crisp,
   * not washed by the `scrolled` fade over the very history it sits in. Every
   * on-screen match in `search`; the one the bar is on in `search_cur`, which
   * is what tells "this one" from "all of them". */
  draw_search_marks(d->a, d->s, n);
  draw_hover_path(d->a, d->s, n);
  /* A compact pane's chrome is the ring of shared line it sits inside — one
   * cell out on every side — rather than the rect's own edge; the state
   * passes (a bell's flash, a theme's chrome chain) land there instead. The
   * shared cells belong to the neighbours too, so a chain that recolours an
   * *unfocused* frame will also touch the focused pane's stretch of a shared
   * line: two owners is what sharing means. */
  rect_t chrome_r = n->rect;
  if (compact_pane(d->a, n) && chrome_r.x && chrome_r.y) {
    chrome_r.x--;
    chrome_r.y--;
    chrome_r.w = (uint16_t)(chrome_r.w + 2);
    chrome_r.h = (uint16_t)(chrome_r.h + 2);
  }
  shade_chrome(d->a, d->s, n, chrome_r, &n->content);
  /* Over the contents and under the guides: the status row of a compact pane
   * overlays its last content row — there is no bottom border to carry it —
   * so it has to go on after the pane composed and shaded. */
  if (compact_pane(d->a, n)) {
    bool focused = n == cur(d->a)->focus;
    draw_pane_status(d->a, d->s, n, focused ? FRAME_FOCUS : FRAME_IDLE,
                     focused);
  }
  draw_split_guide(d->a, d->s, n);
  draw_float_guide(d->a, d->s, n);
  draw_drop_zones(d->a, d->s, n);
}

struct bellsearch {
  bool found;
};
static void bell_cb(node_t *n, void *ud) {
  struct bellsearch *b = ud;
  if (pane_bell(n->pane)) b->found = true;
}
static bool tab_has_bell(tab_t *t) {
  struct bellsearch b = {false};
  walk(t->root, bell_cb, &b);
  return b.found;
}

/* Spaces out to `w` cells, so a row's fill -- an active tab's, a drop
 * target's, a themed status band's -- is the row and not the word sitting on
 * it. Three copies of this loop wanted to exist; this is the one. */
static void pad_cells(char *text, size_t cap, uint16_t w) {
  size_t len = strlen(text);
  while (cells(text) < w && len + 1 < cap) {
    text[len++] = ' ';
    text[len] = 0;
  }
}

/* What a tab is called on screen: its name, else its purpose, else the
 * directory its focused pane is in. Shared by the cell and by the hover hint,
 * which is where a slim sidebar -- numbers only -- still tells you which tab
 * a number is; two derivations would be two answers. `buf` holds the derived
 * one; the result may point into the tab instead, and is "" for none. */
const char *tab_display_name(app_t *a, size_t i, char *buf, size_t cap) {
  tab_t *t = &a->tabs[i];
  const char *nm = t->name[0] ? t->name : (t->purpose[0] ? t->purpose : "");
  /* An unnamed tab borrows the name of the directory its focused pane is in
   * -- the kernel's answer, so a `cd` moves the label with you. The focused
   * pane rather than any consensus of the tab's panes: when they disagree,
   * the one you are typing into is what the tab is about, and a rule anyone
   * can predict beats a cleverer one nobody can. Derived at draw time and
   * never stored, so a real name or a purpose wins the moment one exists. */
  if (!nm[0]) {
    node_t *f = t->focus ? t->focus : first_leaf_of(t->root);
    char path[PATH_MAX];
    const char *cwd =
        f && f->pane ? live_cwd(f->pane, path, sizeof path) : NULL;
    if (cwd && cwd[0]) {
      const char *home = getenv("HOME");
      if (home && home[0] && strcmp(cwd, home) == 0) {
        nm = "~";
      } else {
        const char *base = strrchr(cwd, '/');
        snprintf(buf, cap, "%s", base && base[1] ? base + 1 : cwd);
        nm = buf;
      }
    }
  }
  return nm;
}

/* One tab's cell, wherever the strip lives. Paints the label at (x, y) under
 * the shared rules -- active weight, hover colour, the rename editor, the
 * bell, the drop target -- and registers the hit. `max_w` is 0 for the top
 * strip, where the label chooses its own width; the sidebar passes its row
 * width, which truncates a long name and widens the click target to the whole
 * row. Returns the width taken, which is what the strip advances by. */
static uint16_t draw_tab_cell(app_t *a, screen_t *s, size_t i, uint16_t x,
                              uint16_t y, uint16_t max_w, bool dragging_pane) {
  tab_t *t = &a->tabs[i];
  char label[96];
  char derived[80];
  const char *nm = tab_display_name(a, i, derived, sizeof derived);
  /* A pane that rang in a tab you are not looking at is invisible without
   * this, and that is the case the whole indicator exists for. */
  bool rang = CFG.bell_indicator && tab_has_bell(t);

  /* Renaming: the tab's own cell becomes the editor, in the editor's
   * colours, so a half-typed name can never be mistaken for the tab's real
   * one. The caret is part of the label, so the width below — and therefore
   * the hit — is the width of what is actually drawn. */
  bool editing = a->renaming == RENAME_TAB && a->rename_id == t->id;

  /* The number at the far end instead of in front of the name (`tab_bar_index
   * "right"`). Only a sidebar has a far end -- a strip tab is as wide as its
   * label, and there is nothing to align against -- and only when the row can
   * spare the columns: on a narrow one the name is what you came for, so the
   * number goes back in front where it costs two cells rather than a column.
   * Never while renaming, where the whole cell is the editor. */
  /* In a sidebar the label's indent is the strip's own left padding, and its
   * right padding is cells the name may not have; in the top strip a tab is
   * as wide as its label and the single space each side *is* the plate. */
  uint16_t padl = max_w ? CFG.tab_pad_left : 1;
  uint16_t padr = max_w ? CFG.tab_pad_right : 1;

  /* tab_bar_slim: the row is the number and the bell and nothing else. The
   * number is right-aligned to the widest one, so 9 and 10 end in the same
   * column, and the bell takes the right padding after it rather than a
   * space of its own -- the width was summed that way (app_tab_bar_cols),
   * so the mark lands one space after the number whatever the padding. */
  bool slim = max_w && CFG.tab_bar_slim;
  int digits = 1;
  for (size_t n = a->ntabs; n >= 10; n /= 10) digits++;
  uint16_t bell_tail = slim ? padr : 1;

  char idx[16] = "";
  bool right_idx = false;
  if (max_w && !slim && !editing && CFG.tab_bar_index == TAB_INDEX_RIGHT) {
    snprintf(idx, sizeof idx, "%zu%*s", i + 1, (int)padr, "");
    uint16_t iw = (uint16_t)cells(idx);
    right_idx = max_w >= (uint16_t)(iw + 5);
    if (!right_idx) idx[0] = 0;
  }

  if (editing)
    snprintf(label, sizeof label, "%*s%s\u2588%*s", (int)padl, "",
             a->rename_buf, (int)padr, "");
  else if (slim)
    snprintf(label, sizeof label, "%*s%*zu", (int)padl, "", digits, i + 1);
  else if (right_idx)
    snprintf(label, sizeof label, "%*s%s", (int)padl, "", nm[0] ? nm : "");
  else if (nm[0])
    snprintf(label, sizeof label, "%*s%zu:%s%*s", (int)padl, "", i + 1, nm,
             (int)padr, "");
  else
    snprintf(label, sizeof label, "%*s%zu%*s", (int)padl, "", i + 1, (int)padr,
             "");

  /* A pinned width cuts the label to fit -- bell and number budgeted first,
   * so neither is what a long name eats -- and then pads it out, so the
   * active fill and the hover read as the whole row rather than as the word
   * on it. */
  if (max_w) {
    uint16_t budget = max_w;
    if (rang) {
      uint16_t bw = (uint16_t)(cells(CFG.bell_mark) + bell_tail);
      budget = budget > bw ? (uint16_t)(budget - bw) : 0;
    }
    if (right_idx) {
      uint16_t iw = (uint16_t)cells(idx);
      budget = budget > iw ? (uint16_t)(budget - iw) : 0;
    }
    /* A name long enough to reach the number has to stop one cell short of
     * it: `verylongproje2` is a tab called verylongproje2, and the reader has
     * no way to know otherwise. The cell comes back as padding below, so the
     * plate is still unbroken. */
    uint16_t cut = right_idx && budget ? (uint16_t)(budget - 1) : budget;
    /* The slim bar's editor is a few cells wide, and the end of what you are
     * typing -- the caret -- is the part you need to see, so it is the start
     * that scrolls off. */
    while (slim && editing && label[0] && cells(label) > cut) {
      size_t skip = 1;
      while ((label[skip] & 0xc0) == 0x80) skip++;
      memmove(label, label + skip, strlen(label + skip) + 1);
    }
    while (label[0] && cells(label) > cut) {
      size_t len = strlen(label);
      do len--;
      while (len && (label[len] & 0xc0) == 0x80); /* whole UTF-8 sequences */
      label[len] = 0;
    }
    pad_cells(label, sizeof label, budget);
  }

  bool active = i == a->cur;
  uint16_t attrs = active ? ATTR_BOLD : 0;
  /* Two independent signals: weight says which tab you are in, colour says
   * where the pointer is. Drawn once to learn the width, then again in the
   * hover colour if that width turns out to be under the pointer — which
   * costs a repaint of a few cells and guarantees the lit cells are the
   * registered ones. */
  /* Every tab is a plate: the active one in the accent, the rest in
   * `tab_idle_bg`. The quiet fill is what makes a strip of labels read as
   * tabs — where one ends and the next begins, and how far the row the
   * pointer will hit actually extends — and it is what the active fill is
   * brighter *than*. A theme that wants the old bare strip sets it to its own
   * background. */
  uint16_t w = screen_text(
      s, x, y, label, editing ? RENAME_FG : (active ? TAB_ACTIVE_FG : TAB_IDLE),
      editing ? RENAME_BG : (active ? TAB_ACTIVE_BG : TAB_IDLE_BG),
      editing ? ATTR_BOLD : attrs);
  /* Hovering keeps the tab's own fill — the active one because it is still
   * the tab you are in, an inactive one because losing its plate under the
   * pointer would read as the tab going away — so the feedback lands on the
   * text, which brightens. */
  /* The bell keeps its own colour here too, rather than taking the tab's —
   * an indicator drawn in the same dim grey as the label it sits next to is
   * an indicator you have to already be looking for. */
  if (rang) {
    char mark[24];
    snprintf(mark, sizeof mark, "%s%*s", CFG.bell_mark, (int)bell_tail, "");
    w = (uint16_t)(w + screen_text(s, (uint16_t)(x + w), y, mark, BELL_C,
                                   active ? TAB_ACTIVE_BG : TAB_IDLE_BG,
                                   ATTR_BOLD));
  }
  /* The number, after whatever the label and the bell took, which is where
   * the row's right edge now is. Drawn in the tab's own colours rather than
   * in the sidebar's counting grey: it is part of the tab, and a number in a
   * third colour would read as a third thing on the row. */
  if (*idx)
    w = (uint16_t)(w + screen_text(s, (uint16_t)(x + w), y, idx,
                                   active ? TAB_ACTIVE_FG : TAB_IDLE,
                                   active ? TAB_ACTIVE_BG : TAB_IDLE_BG,
                                   attrs));

  uint16_t hit_w = max_w ? max_w : w;
  if (!editing && ptr_on(a, x, y, hit_w, 1)) {
    screen_text(s, x, y, label, active ? TAB_ACTIVE_HOVER_FG : TAB_HOVER,
                active ? TAB_ACTIVE_BG : TAB_IDLE_BG, attrs | ATTR_BOLD);
    /* The number brightens with the label: hovering half a row and leaving
     * the other half dim would read as two things, one of them lit. */
    if (*idx)
      screen_text(s, (uint16_t)(x + hit_w - cells(idx)), y, idx,
                  active ? TAB_ACTIVE_HOVER_FG : TAB_HOVER,
                  active ? TAB_ACTIVE_BG : TAB_IDLE_BG, attrs | ATTR_BOLD);
  }

  /* While a pane is in your hand, every tab it does not already live in is
   * somewhere it could go, and `ptr_on` says nothing during a drag by design --
   * so the strip has to draw the drop states itself. Same two states the panes
   * use: all the candidates in the drop colour, and the one under the pointer
   * filled, because these are all targets and that is the one you are on. */
  if (dragging_pane) {
    node_t *held = pane_by_id(a, a->drag.src);
    bool mine = held && tab_of(a, held) == i;
    if (!mine) {
      bool on = a->drag.tab_target == t->id;
      screen_text(s, x, y, label, on ? TAB_ACTIVE_HOVER_FG : DROP_C,
                  on ? DROP_C : NO_COLOR, attrs | ATTR_BOLD);
      if (*idx)
        screen_text(s, (uint16_t)(x + hit_w - cells(idx)), y, idx,
                    on ? TAB_ACTIVE_HOVER_FG : DROP_C, on ? DROP_C : NO_COLOR,
                    attrs | ATTR_BOLD);
    }
  }
  char action[48];
  snprintf(action, sizeof action, "tab:%u", t->id);
  hit_add(&s->hits, x, y, hit_w, 1, action);
  return hit_w;
}

/* In the strip, a bare mark, spaced like the frame's own buttons rather than
 * spelled out. It used to read "+tab", because a pane frame carried a "+" for
 * splitting and two verbs that look identical is a UI bug the fork shipped.
 * That "+" went when the border became the button, so the collision it was
 * avoiding no longer exists and the word was left explaining itself to
 * nobody: in the strip the mark sits at the end of a row of tabs, where what
 * it does is plain from the company it keeps.
 *
 * A sidebar row is not that. It is a row of its own with columns to spare,
 * and a lone glyph on it reads as decoration rather than as a button -- the
 * hint under the pointer cannot rescue it either, because you have to suspect
 * a thing is a button before you hover it. So given the room it says the
 * word, and the word is the one `hint_for` already gives this action rather
 * than a second name for the same thing.
 *
 * `max_w` is the row to fill; 0 is the strip's natural width. Three cells at
 * minimum for the same reason the frame's buttons are: a one-cell target is a
 * thing you miss with a mouse. */
static void draw_newtab_button(app_t *a, screen_t *s, uint16_t x, uint16_t y,
                               uint16_t max_w, bool dragging_pane) {
  char btn[64];
  /* The same indent the labels take, so the button lines up with the list it
   * sits under rather than with the frame. */
  int padl = max_w ? (int)CFG.tab_pad_left : 1;
  if (max_w && (uint16_t)(cells(CFG.newtab_mark) + 10) <= max_w)
    snprintf(btn, sizeof btn, "%*s%s new tab ", padl, "", CFG.newtab_mark);
  else
    snprintf(btn, sizeof btn, "%*s%s ", padl, "", CFG.newtab_mark);
  /* Padded out on a sidebar row for the same reason a tab's label is: the
   * hover and the drop fill are the row, not the word sitting on it. */
  if (max_w) pad_cells(btn, sizeof btn, max_w);
  uint16_t w = screen_text(s, x, y, btn, TAB_IDLE, NO_COLOR, 0);
  uint16_t hit_w = max_w ? max_w : w;
  if (ptr_on(a, x, y, hit_w, 1))
    screen_text(s, x, y, btn, TAB_HOVER, NO_COLOR, ATTR_BOLD);
  /* The button that makes a tab is also a place to drop a pane into one. */
  if (dragging_pane)
    screen_text(s, x, y, btn,
                a->drag.new_tab_target ? TAB_ACTIVE_HOVER_FG : DROP_C,
                a->drag.new_tab_target ? DROP_C : NO_COLOR, ATTR_BOLD);
  hit_add(&s->hits, x, y, hit_w, 1, "newtab");
}

void draw_tab_strip(app_t *a, screen_t *s) {
  /* A pane is being carried: the strip is a row of destinations for as long as
   * that is true. Worked out once rather than per tab. */
  bool dragging_pane = a->drag.kind == DRAG_TITLE && a->drag.moved;
  uint16_t x = CFG.status_pad;
  uint16_t y = CFG.compact ? 0 : CFG.gap; /* compact spends no row on air */

  /* Right side first, so a long tab list can never eat the indicators — the
   * same budgeting rule as the split button and the OSC buttons. */
  uint16_t right =
      (uint16_t)(s->cols > CFG.status_pad ? s->cols - CFG.status_pad : s->cols);
  char info[64];
  size_t np = app_pane_count(a);
  snprintf(info, sizeof info, "%zu pane%s", np, np == 1 ? "" : "s");
  uint16_t iw = (uint16_t)strlen(info);
  if (right > iw + 4) {
    screen_text(s, (uint16_t)(right - iw), y, info, TAB_COUNT, NO_COLOR, 0);
    right = (uint16_t)(right - iw - 1);
  }
  if (a->prefix) { /* the prefix is a mode: say so, and say which key */
    /* Rendered from the binding rather than written out, because it was
     * written out: the badge said "C-a" whatever you had configured, which is
     * the one place a rebound prefix could still lie to you. Measured too --
     * a prefix is not always three columns wide (`C-space`, `M-\``). */
    char pfx[24];
    config_chord_name(CFG.prefix_key, CFG.prefix_mods, pfx, sizeof pfx);
    uint16_t pw = cells(pfx);
    if (right > pw + 2) {
      screen_text(s, (uint16_t)(right - pw), y, pfx, PREFIX_FG, PREFIX_BG,
                  ATTR_BOLD);
      right = (uint16_t)(right - pw - 1);
    }
  }

  for (size_t i = 0; i < a->ntabs && x < right; i++)
    x = (uint16_t)(x + draw_tab_cell(a, s, i, x, y, 0, dragging_pane));

  if (CFG.newtab_button) {
    uint16_t bw = (uint16_t)(cells(CFG.newtab_mark) + 2);
    /* The air before the button, in the axis this strip runs along. Given up
     * before the button is, the same rule the sidebar's frame follows:
     * spacing must not be what costs you the thing it is spacing. */
    uint16_t pad = CFG.newtab_pad;
    while (pad && x + pad + bw > right) pad--;
    if (bw > 2 && x + pad + bw <= right)
      draw_newtab_button(a, s, (uint16_t)(x + pad), y, 0, dragging_pane);
  }
}

/* The same strip stood on its side: one tab per row down the edge the config
 * chose, the `+` on the row after the last tab, and the strip's indicators
 * (pane count, prefix badge) on the bottom rows -- reserved first, the same
 * budgeting rule the horizontal strip applies from the right, so a long tab
 * list can never eat them. The status line below keeps the full width; the
 * sidebar stops above it. */
/* The status rows a tab contributes to the sidebar: what each pane inside
 * said through OSC 5577, or -- for a pane that is dead rather than suspended
 * -- how it died, which is the same substitution the pane's own frame makes
 * (draw_pane_status): a program that is gone cannot mean whatever it last
 * asked us to show. Collected in tree order, pane id kept so the row can be
 * a `find:` target: clicking a status jumps to the pane that said it. */
struct tabstatus {
  struct {
    /* Matches pane_status's own slot (pane.c), so what a pane said is what
     * gets here: at one line the drawing cuts it to the sidebar's width
     * anyway, but wrapped over several it is the whole string that has to
     * survive the trip, and a shorter buffer would silently decide how much
     * of it could ever be shown. */
    char text[256];
    uint32_t pane;
    bool busy; /* the program says this is still happening */
  } row[16];
  size_t n;     /* rows kept */
  size_t total; /* rows there were, so the cap can say "and more" */
};

static void tabstatus_cb(node_t *n, void *ud) {
  struct tabstatus *ts = ud;
  if (!n->pane) return;
  char text[256] = {0};
  if (!pane_alive(n->pane) && !pane_suspended(n->pane))
    exit_words(n->pane, text, sizeof text);
  else
    snprintf(text, sizeof text, "%s", pane_status(n->pane));
  if (!text[0]) return;
  ts->total++;
  if (ts->n >= sizeof ts->row / sizeof *ts->row) return;
  snprintf(ts->row[ts->n].text, sizeof ts->row[0].text, "%s", text);
  ts->row[ts->n].pane = n->id;
  ts->row[ts->n].busy = pane_status_busy(n->pane);
  ts->n++;
}

/* Cut `text` to `budget` cells at a UTF-8 boundary, saying so: the last cell
 * becomes an ellipsis, because a status cut silently reads as complete --
 * "building 3" is a different fact than "building 3/7". */
static void fit_status(char *text, size_t cap, uint16_t budget) {
  if (cells(text) <= budget) return;
  while (text[0] && cells(text) > (uint16_t)(budget > 0 ? budget - 1 : 0)) {
    size_t len = strlen(text);
    do len--;
    while (len && (text[len] & 0xc0) == 0x80);
    text[len] = 0;
  }
  size_t len = strlen(text);
  if (len + 4 <= cap) memcpy(text + len, "\u2026", 4);
}

/* Force the ellipsis on, whether or not the row is full: fit_status only cuts
 * a row that overflows, and a wrapped status can stop mid-sentence on a row
 * with cells to spare. Silence there would read as "that is all it said". */
static void mark_cut(char *row, size_t cap, uint16_t width) {
  while (row[0] && (uint16_t)(cells(row) + 1) > width) {
    size_t len = strlen(row);
    do len--;
    while (len && (row[len] & 0xc0) == 0x80);
    row[len] = 0;
  }
  size_t len = strlen(row);
  if (len + 4 <= cap) memcpy(row + len, "\u2026", 4);
}

/* One frame of `busy_mark`, by wall clock, into `out`; false when the mark is
 * empty. `spins` says whether the mark has more than one frame in it, which is
 * the only thing that costs the session a frame clock -- a static mark is a
 * mark, and a mark does not need repainting.
 *
 * Time rather than a counter for the same reason the rest of this file derives
 * rather than remembers: two sidebars drawn from one session (several clients
 * attached) show the same frame, and a frame dropped under load is a frame
 * skipped rather than a spinner that limps behind. */
static bool busy_frame(char *out, size_t cap, bool *spins) {
  const char *m = CFG.busy_mark;
  *spins = false;
  while (*m == ' ') m++;
  if (!*m) return false;
  size_t n = 0;
  const char *starts[16];
  size_t lens[16];
  for (const char *p = m; *p && n < 16;) {
    while (*p == ' ') p++;
    if (!*p) break;
    const char *e = p;
    while (*e && *e != ' ') e++;
    starts[n] = p;
    lens[n] = (size_t)(e - p);
    n++;
    p = e;
  }
  if (!n) return false;
  *spins = n > 1;
  size_t i = 0;
  if (n > 1) {
    uint16_t step = CFG.busy_ms ? CFG.busy_ms : 120;
    i = (size_t)((uint64_t)(now_ms_() / step) % n);
  }
  size_t len = lens[i] < cap - 1 ? lens[i] : cap - 1;
  memcpy(out, starts[i], len);
  out[len] = 0;
  return true;
}

#define STATUS_WRAP_MAX 8 /* rows one status may ever take */
#define STATUS_ROW_CAP 256

/* Break `text` into at most `max` rows of `width` cells, at a space where one
 * offers itself and mid-word where none does -- a sixteen-cell column has
 * words wider than itself in it (paths, hashes), and refusing to split them
 * would leave the row empty. Returns rows written; the last is ellipsised if
 * anything is left over. */
static size_t wrap_cells(const char *text, uint16_t width, size_t max,
                         char out[][STATUS_ROW_CAP]) {
  if (!width || !max) return 0;
  size_t n = 0;
  const char *p = text;
  while (*p && n < max) {
    while (*p == ' ') p++; /* a row never starts with the break it came from */
    if (!*p) break;
    size_t len = 0, brk = 0;
    uint16_t used = 0;
    while (p[len]) {
      size_t clen = 1;
      while ((p[len + clen] & 0xc0) == 0x80) clen++;
      char one[8];
      size_t copy = clen < sizeof one ? clen : sizeof one - 1;
      memcpy(one, p + len, copy);
      one[copy] = 0;
      uint16_t w = cells(one);
      if ((uint16_t)(used + w) > width) break;
      used = (uint16_t)(used + w);
      len += clen;
      if (p[len] == ' ') brk = len; /* the last break point that still fits */
    }
    if (!p[len])
      brk = len; /* what is left fits whole */
    else if (!brk)
      brk = len;     /* one long word: split it rather than stall */
    if (!brk) break; /* not even one cell of room */
    if (brk >= STATUS_ROW_CAP) brk = STATUS_ROW_CAP - 1;
    memcpy(out[n], p, brk);
    out[n][brk] = 0;
    p += brk;
    n++;
  }
  while (*p == ' ') p++;
  if (*p && n) mark_cut(out[n - 1], STATUS_ROW_CAP, width);
  return n;
}

void draw_tab_sidebar(app_t *a, screen_t *s) {
  bool dragging_pane = a->drag.kind == DRAG_TITLE && a->drag.moved;
  bool left = app_tab_bar_side(a) == TAB_BAR_LEFT;
  uint16_t sw = app_tab_bar_cols(a);
  uint16_t x = left ? 0 : (uint16_t)(s->cols > sw ? s->cols - sw : 0);
  uint16_t top = CFG.compact ? 0 : CFG.gap; /* the strip's own row rule */
  /* The bottom mirrors the top: the same air under the sidebar as over it,
   * and the status line's row above that, which is where the panes stop too
   * (tab_area). Leaving the gap out put the frame's bottom line on the status
   * line's own row, one below the panes', where the line's text then printed
   * straight through it. Compact has no air, so this is the old arithmetic. */
  uint16_t below =
      (uint16_t)((CFG.compact ? 0 : CFG.gap) + (CFG.status_line ? 1 : 0));
  uint16_t limit = (uint16_t)(s->rows > below ? s->rows - below : 0);

  /* The frame, when asked for: the sidebar framed the way panes are framed,
   * so it reads as part of the chrome rather than as text floating beside
   * it. Strokes, not glyphs picked by hand -- in compact mode the inner
   * vertical lands on the tab area's own ring column and the union makes
   * the junctions, so the sidebar and the ring come out as one figure. Too
   * few rows or columns to afford the lines, and the frame is dropped
   * before the list is: chrome must not displace what it is chrome for. */
  uint16_t cx = x, cw = sw;
  /* A slim bar was measured with its frame in it, so the frame always has
   * the columns it was given; only the wide bar's narrowing can starve it. */
  bool slim = CFG.tab_bar_slim;
  bool chrome =
      CFG.tab_bar_chrome && limit > (uint16_t)(top + 3) && sw >= (slim ? 3 : 6);
  if (chrome) {
    rect_t in;
    in.y = (uint16_t)(top + 1);
    in.h = (uint16_t)(limit - top - 2);
    if (CFG.compact) {
      /* One vertical of our own (the screen edge); the other is the ring's. */
      in.x = left ? 1 : x;
      in.w = (uint16_t)(sw - 1);
      cx = in.x;
      cw = (uint16_t)(sw - 1);
    } else {
      in.x = (uint16_t)(x + 1);
      in.w = (uint16_t)(sw - 2);
      cx = in.x;
      cw = (uint16_t)(sw - 2);
    }
    stroke_ring(s, in, FRAME_IDLE, 0, true);
    limit--; /* the bottom line's row */
  }

  /* The strip's row rule, plus the frame's top line, plus the configured air
   * above the list. The pad is where the drawing starts, not a layout fact:
   * the panes' rect is the same with pad 0 and pad 5, so tuning it repaints
   * without reflowing anyone. */
  uint16_t y = (uint16_t)(top + (chrome ? 1 : 0) + CFG.tab_pad_top);

  /* The indent everything on a row starts at, and the width it has to work
   * in. Inside the plate, not outside it: a tab's fill still spans the whole
   * row, because the row is what you click and a highlight that stopped short
   * of the frame would read as a highlighted word. */
  uint16_t ix = (uint16_t)(cx + (cw > CFG.tab_pad_left ? CFG.tab_pad_left : 0));

  /* Air at the bottom, taken before anything is placed against the bottom
   * edge -- and given up when the rows are not there to spare, like every
   * other piece of air in this strip. */
  {
    uint16_t pad = CFG.tab_pad_bottom;
    while (pad && limit <= (uint16_t)(y + pad)) pad--;
    limit = (uint16_t)(limit - pad);
  }

  /* Bottom rows first: what the horizontal strip keeps on its right. Indented
   * one cell to sit under the labels' own leading space -- at cx exactly, the
   * count reads flush against whatever the column starts with: the screen
   * edge, the compact ring's corner, or the frame's own line. */
  /* Measured against what is left of the row after the indent, not the whole
   * row: the text starts at ix, and a count that "fit" the row from cx would
   * run off the end of it into the panes. The slim bar has no room for the
   * words and leaves the count to the status line's `pane n/m`. */
  uint16_t iw = (uint16_t)(cx + cw > ix ? cx + cw - ix : 0);
  char info[64];
  size_t np = app_pane_count(a);
  snprintf(info, sizeof info, "%zu pane%s", np, np == 1 ? "" : "s");
  if (!slim && limit > y && strlen(info) <= iw) {
    limit--;
    screen_text(s, ix, limit, info, TAB_COUNT, NO_COLOR, 0);
  }
  if (a->prefix) { /* the prefix is a mode: say so, and say which key */
    char pfx[24];
    config_chord_name(CFG.prefix_key, CFG.prefix_mods, pfx, sizeof pfx);
    if (limit > y && cells(pfx) <= iw) {
      limit--;
      screen_text(s, ix, limit, pfx, PREFIX_FG, PREFIX_BG, ATTR_BOLD);
    }
  }

  /* No statuses on a slim bar: a column a few cells wide has nowhere to put
   * a sentence, and the point of it is that there is nothing but numbers. */
  uint16_t cap = slim ? 0 : CFG.tab_bar_status;
  if (cap > 16) cap = 16; /* the collector keeps no more than that */
  /* A row the button will want, so the statuses cannot spend it. The pad is
   * not reserved: it already gives itself up a cell at a time. */
  uint16_t btn_rows =
      (CFG.newtab_button && cells(CFG.newtab_mark)) ? (uint16_t)1 : (uint16_t)0;
  for (size_t i = 0; i < a->ntabs && y < limit; i++) {
    /* Air between one tab and the next. Before the label rather than after
     * the statuses, so it is the gap between two tabs and not a trailing
     * margin under the last one -- the space before the first is
     * tab_bar_pad's and the space before the button is newtab_pad's, and
     * neither should be paid twice.
     *
     * Given up a row at a time when the list is short of room, ahead of
     * anything that means something: a gap that pushed a tab off the bottom
     * would be spacing costing you the thing it spaces. */
    if (i) {
      uint16_t g = CFG.tab_gap;
      /* This tab's own label, the ones after it, and the button. */
      uint16_t need = (uint16_t)(a->ntabs - i + btn_rows);
      while (g && (uint16_t)(y + g + need) > limit) g--;
      y = (uint16_t)(y + g);
      if (y >= limit) break;
    }
    draw_tab_cell(a, s, i, cx, y, cw, dragging_pane);
    y++;
    if (!cap) continue;

    /* The floor statuses may not dig through: one row for each tab still to
     * be drawn, plus the button's.
     *
     * The list is the navigation and a status is an annotation on it, so a
     * chatty pane must not be able to cost you a tab. It could: rows were
     * spent in tab order until they ran out, and four tabs of three talking
     * panes in a short terminal left the fourth with no row and no hit --
     * not clipped, *unreachable*, along with the new-tab button. What gives
     * way instead is the annotation, the same order the strip already uses
     * when it is short of room: the pad, then the extra statuses, then the
     * statuses, never the thing they are about. */
    uint16_t keep = (uint16_t)(a->ntabs - i - 1);
    uint16_t floor = (uint16_t)(keep + btn_rows) < limit
                         ? (uint16_t)(limit - keep - btn_rows)
                         : 0;
    uint16_t room = y < floor ? (uint16_t)(floor - y) : 0;

    struct tabstatus ts = {0};
    walk(a->tabs[i].root, tabstatus_cb, &ts);
    /* Whatever the cap allowed, this tab's share of what is left may be less.
     * The "and more" row is measured against the smaller of the two, so a
     * list cut short by the height still says it was cut. */
    size_t allow = cap < room ? cap : room;

    /* How many rows one status may wrap onto -- never more than this tab's
     * whole allowance, since a paragraph that would push every other pane
     * off the sidebar is not a paragraph anyone asked for. */
    size_t lines = CFG.tab_bar_status_lines ? CFG.tab_bar_status_lines : 1;
    if (lines > STATUS_WRAP_MAX) lines = STATUS_WRAP_MAX;
    if (lines > allow) lines = allow;
    /* The text column: the row minus the strip's own padding, which is what
     * puts a status in the column its tab's name starts in. */
    uint16_t inset = (uint16_t)(CFG.tab_pad_left + CFG.tab_pad_right);
    uint16_t tw = cw > inset ? (uint16_t)(cw - inset) : 1;

    /* Lay the statuses out before drawing any, because whether the last row
     * has to become an ellipsis depends on what did not fit -- and with
     * wrapping that is no longer "one row, one status". */
    char rows[16][STATUS_WRAP_MAX][STATUS_ROW_CAP];
    size_t nrows[16];
    size_t want = 0;
    for (size_t j = 0; j < ts.n; j++) {
      if (lines <= 1) {
        /* The unwrapped row, cut where the column ends rather than at the
         * last word before it. A single line has no next row to move the
         * word to, so breaking early would just spend cells on nothing --
         * the reason to prefer a word boundary only exists once there is
         * somewhere for the word to go. */
        snprintf(rows[j][0], STATUS_ROW_CAP, "%s", ts.row[j].text);
        fit_status(rows[j][0], STATUS_ROW_CAP, tw);
        nrows[j] = 1;
      } else {
        nrows[j] = wrap_cells(ts.row[j].text, tw, lines, rows[j]);
      }
      if (!nrows[j]) nrows[j] = 1, rows[j][0][0] = 0;
      want += nrows[j];
    }
    /* Something was already dropped by the collector, or will not fit here. */
    bool cut = ts.total > ts.n || want > allow;
    size_t budget = cut && allow ? allow - 1 : allow; /* the "and more" row */
    size_t nshow = 0, used = 0;
    for (size_t j = 0; j < ts.n; j++) {
      if (used + nrows[j] > budget) break;
      used += nrows[j];
      nshow++;
    }
    /* Only say "and more" if something really is missing: a status list that
     * fits exactly must not claim otherwise. */
    bool ell = nshow < ts.n || ts.total > ts.n;

    for (size_t j = 0; j < nshow && y < limit; j++) {
      /* Hover is tested over the whole status, not each row: the rows are
       * one door between them, and lighting up only the line under the
       * pointer would suggest they are separate ones. */
      bool hot = ptr_on(a, cx, y, cw, (uint16_t)nrows[j]);
      /* Alternate panes sit on alternate bands. Wrapped, the rows under a
       * tab are a paragraph per pane rather than a line per pane, and the
       * shape alone no longer says where one ends -- so the band does. At
       * one line there is nothing to disambiguate and the row keeps the
       * terminal's own background, which a translucent one cares about. */
      color_t band = TAB_STATUS_BG;
      if (lines > 1 && (j % 2)) band = TAB_STATUS_STRIPE;

      /* A pane that says it is still working: its rows in the busy colour,
       * and a spinner in the column the padding would otherwise leave blank.
       * The mark goes on the first row only -- it belongs to the status, not
       * to each line it wrapped onto -- and the colour carries the rest,
       * which is also what a sidebar with no padding to spare falls back to.
       *
       * This is the one thing a status line cannot say about itself: the text
       * of a finished `make test` and a running one is the same text. */
      bool busy = ts.row[j].busy;
      char spin[16] = "";
      bool spins = false;
      bool marked =
          busy && CFG.tab_pad_left && busy_frame(spin, sizeof spin, &spins);
      if (marked && spins) a->animating = true;

      for (size_t k = 0; k < nrows[j] && y < limit; k++, y++) {
        char text[STATUS_ROW_CAP + 8];
        /* One leading space, which is the label's own -- a status starts in
         * the column its tab's name starts in, rather than indented under
         * it.
         *
         * It used to be three. Indentation is a fine way to say "this
         * belongs to the row above" and a poor way to spend a sixteen-column
         * sidebar, where three columns is a fifth of everything a status has
         * to say itself in. The slant below says the same thing in none of
         * them, and the band says which pane said it. */
        snprintf(text, sizeof text, "%*s%s", (int)CFG.tab_pad_left, "",
                 rows[j][k]);
        pad_cells(text, sizeof text, cw); /* so a themed band covers the row */
        /* Italic, and ambient in colour: these are annotations until pointed
         * at. The slant is what separates them from the labels, rather than
         * a colour, because a monochrome theme has no colour to spare and
         * would be left with none -- tab_status_fg/bg are there for themes
         * that do. The hover brightening doubles as the affordance that the
         * row is a door; the hint under the pointer says where it leads. */
        screen_text(s, cx, y, text,
                    hot    ? TAB_HOVER
                    : busy ? TAB_STATUS_BUSY
                           : TAB_STATUS_FG,
                    band, hot ? ATTR_BOLD : ATTR_ITALIC);
        /* The first column of the indent, on the first row only: the mark
         * belongs to the status, not to each line it wrapped onto. It takes a
         * column the padding was holding blank, so nothing moves when a
         * program starts or stops working -- a list that reflowed on every
         * `make` would be worse than no mark -- and whatever padding is left
         * after it is the air between the mark and the words. At
         * `tab_bar_padding`'s default of two columns that is one space; at
         * one column they stand shoulder to shoulder, which is the squashed
         * look and now something you ask for rather than something you get. */
        if (marked && k == 0)
          screen_text(s, cx, y, spin, hot ? TAB_HOVER : TAB_STATUS_SPINNER,
                      band, 0);
        char act[24];
        snprintf(act, sizeof act, "find:%u", ts.row[j].pane);
        hit_add(&s->hits, cx, y, cw, 1, act);
      }
    }
    if (ell && y < limit && used < allow) {
      char text[STATUS_ROW_CAP + 8];
      snprintf(text, sizeof text, "%*s\u2026", (int)CFG.tab_pad_left, "");
      pad_cells(text, sizeof text, cw);
      screen_text(s, cx, y, text, TAB_STATUS_FG, TAB_STATUS_BG, ATTR_ITALIC);
      y++; /* an ellipsis is not a door: no hit */
    }
  }

  if (CFG.newtab_button && cells(CFG.newtab_mark)) {
    /* Blank rows between the list and the button. A sidebar tab is a target
     * the full width of the strip, so the row under the last one is one slip
     * of the pointer away from it -- air is what makes that slip a miss.
     * Shrunk to fit rather than pushing the button off the bottom. */
    uint16_t pad = CFG.newtab_pad;
    while (pad && (uint16_t)(y + pad) >= limit) pad--;
    y = (uint16_t)(y + pad);
    if (y < limit) draw_newtab_button(a, s, cx, y, cw, dragging_pane);
  }
}

/* The space between two of a split's children, or false if they are flush.
 * One implementation, because the drawing, the hit and the corner-finding all
 * have to agree about where a gap is down to the cell. */
static bool gap_rect(node_t *n, size_t i, rect_t *out) {
  if (!n || n->kind != NODE_SPLIT || i + 1 >= n->nkids) return false;
  rect_t a_r = n->kids[i]->rect, b_r = n->kids[i + 1]->rect;
  if (!a_r.w || !b_r.w) return false;
  if (n->dir == SPLIT_COLS) {
    uint16_t x0 = (uint16_t)(a_r.x + a_r.w);
    if (b_r.x <= x0) return false;
    *out = (rect_t){x0, a_r.y, (uint16_t)(b_r.x - x0), a_r.h};
  } else {
    uint16_t y0 = (uint16_t)(a_r.y + a_r.h);
    if (b_r.y <= y0) return false;
    *out = (rect_t){a_r.x, y0, a_r.w, (uint16_t)(b_r.y - y0)};
  }
  return true;
}

struct gapinfo {
  node_t *sp;
  size_t i;
  rect_t r;
};

static size_t collect_gaps(node_t *n, struct gapinfo *out, size_t cap,
                           size_t k) {
  if (!n || n->kind != NODE_SPLIT || k >= cap) return k;
  for (size_t i = 0; i + 1 < n->nkids && k < cap; i++) {
    rect_t g;
    if (!gap_rect(n, i, &g)) continue;
    out[k].sp = n;
    out[k].i = i;
    out[k].r = g;
    k++;
  }
  for (size_t i = 0; i < n->nkids; i++)
    k = collect_gaps(n->kids[i], out, cap, k);
  return k;
}

/* Where a boundary between rows crosses a boundary between columns.
 *
 * The two never overlap in the tree — a column boundary stops where the row
 * boundary begins, because they belong to different splits — so a corner is
 * found by adjacency rather than by intersection: the cells of the row gap
 * that have a column gap running into them from above or below.
 *
 * Both are collected when both are there. In a two-by-two the column boundary
 * above and the one below are separate splits that happen to line up, and
 * moving one without the other would leave a step in what reads as one line. */
void find_corners(app_t *a) {
  a->ncorners = 0;
  if (!a->ntabs || !cur(a)->root) return;

  struct gapinfo g[64];
  size_t n = collect_gaps(cur(a)->root, g, 64, 0);

  /* Every place a column boundary meets a row boundary.
   *
   * They never overlap: whichever way the tree is nested, one of them stops
   * where the other begins. Which one stops depends on the nesting — rows of
   * columns give a full-width row boundary with column boundaries running into
   * it from above and below, columns of rows give a full-height column
   * boundary with row boundaries running into it from the sides — so the test
   * is that the two touch at all, in either axis, rather than one particular
   * arrangement of them.
   *
   * The crossing is always the column boundary's columns by the row
   * boundary's rows, and boundaries are grouped by the crossing they land on.
   * Two that line up are one crossing that moves both, because moving one of a
   * matched pair would put a step in what reads as a single line; two that do
   * not are separate crossings. */
  for (size_t i = 0; i < n; i++) {
    if (g[i].sp->dir != SPLIT_ROWS) continue;
    rect_t h = g[i].r;
    for (size_t j = 0; j < n; j++) {
      if (g[j].sp->dir != SPLIT_COLS) continue;
      rect_t v = g[j].r;

      bool touch_y =
          v.y <= (uint16_t)(h.y + h.h) && h.y <= (uint16_t)(v.y + v.h);
      bool touch_x =
          h.x <= (uint16_t)(v.x + v.w) && v.x <= (uint16_t)(h.x + h.w);
      if (!touch_y || !touch_x) continue;

      rect_t cr = {v.x, h.y, v.w, h.h};
      corner_t *c = NULL;
      for (size_t k = 0; k < a->ncorners; k++) {
        rect_t e = a->corners[k].r;
        if (e.x == cr.x && e.y == cr.y && e.w == cr.w && e.h == cr.h) {
          c = &a->corners[k];
          break;
        }
      }
      if (!c) {
        if (a->ncorners >= 16) break;
        c = &a->corners[a->ncorners++];
        *c = (corner_t){0};
        c->r = cr;
      }

      bool have = false;
      for (size_t k = 0; k < c->nh; k++)
        if (c->h_id[k] == g[i].sp->id && c->h_edge[k] == g[i].i) have = true;
      if (!have && c->nh < 2) {
        c->h_id[c->nh] = g[i].sp->id;
        c->h_edge[c->nh] = g[i].i;
        c->nh++;
      }
      have = false;
      for (size_t k = 0; k < c->nv; k++)
        if (c->v_id[k] == g[j].sp->id && c->v_edge[k] == g[j].i) have = true;
      if (!have && c->nv < 2) {
        c->v_id[c->nv] = g[j].sp->id;
        c->v_edge[c->nv] = g[j].i;
        c->nv++;
      }
    }
  }
}

static int corner_at(app_t *a, uint16_t x, uint16_t y) {
  for (size_t i = 0; i < a->ncorners; i++) {
    rect_t r = a->corners[i].r;
    if (x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h) return (int)i;
  }
  return -1;
}

static bool corner_uses(const corner_t *c, uint32_t id, size_t edge) {
  for (size_t i = 0; i < c->nh; i++)
    if (c->h_id[i] == id && c->h_edge[i] == edge) return true;
  for (size_t i = 0; i < c->nv; i++)
    if (c->v_id[i] == id && c->v_edge[i] == edge) return true;
  return false;
}

/* The gap between two panes is a handle, and nothing about two blank columns
 * says so. So it says it on hover — and says something else once you have hold
 * of it, because "you could move this" and "you are moving this" are different
 * claims and the second one should not have to be inferred from the panes
 * changing size.
 *
 * Dotted while available, doubled and bold while engaged: the same grammar the
 * split guide already uses, where dashes are a possibility and weight is a
 * commitment. */
/* A hint cell is painted only if the boundary still owns it. In classic
 * layouts a gap holds nothing else, so this refuses nothing; on a compact
 * divider the pane below has its title and buttons on the same line, and
 * ruling dots through a name would be the top-row mistake all over again. */
static bool edge_owns(screen_t *s, uint16_t x, uint16_t y) {
  const char *o = hit_test(&s->hits, x, y);
  return o && strncmp(o, "edge:", 5) == 0;
}

static void draw_resize_hint(app_t *a, screen_t *s, node_t *split, size_t idx,
                             rect_t gapr) {
  bool active = a->drag.kind == DRAG_EDGE && a->drag.src == split->id &&
                a->drag.edge == idx;
  /* A corner moves two boundaries, so resting on it arms both of them: the
   * hint has to show what is about to move, not where the pointer is. */
  int ci = -1;
  if (a->drag.kind == DRAG_EDGE && (a->drag.c_nv || a->drag.c_nh)) {
    for (size_t k = 0; k < a->drag.c_nh; k++)
      if (a->drag.c_h[k] == split->id && a->drag.c_hedge[k] == idx)
        active = true;
    for (size_t k = 0; k < a->drag.c_nv; k++)
      if (a->drag.c_v[k] == split->id && a->drag.c_vedge[k] == idx)
        active = true;
  } else if (a->drag.kind == DRAG_NONE) {
    ci = corner_at(a, a->ptr_x, a->ptr_y);
  }
  if (ci >= 0 && (size_t)ci < a->ncorners &&
      corner_uses(&a->corners[ci], split->id, idx)) {
    if (false)
      active = true;
    else if (now_ms_() - a->ptr_still_since >= CFG.hover_delay_ms) {
      uint16_t attrs0 = 0;
      if (split->dir == SPLIT_COLS) {
        uint16_t x = (uint16_t)(gapr.x + gapr.w / 2);
        for (uint16_t y = gapr.y; y < gapr.y + gapr.h; y++)
          if (edge_owns(s, x, y))
            screen_text(s, x, y, "\u250a", RESIZE_C, NO_COLOR, attrs0);
      } else {
        uint16_t y = (uint16_t)(gapr.y + gapr.h / 2);
        for (uint16_t x = gapr.x; x < gapr.x + gapr.w; x++)
          if (edge_owns(s, x, y))
            screen_text(s, x, y, "\u2508", RESIZE_C, NO_COLOR, attrs0);
      }
      return;
    }
  }
  if (!active) {
    /* A pointer busy with anything else is not shopping for a boundary. */
    if (a->drag.kind != DRAG_NONE || !a->ptr_valid) return;
    /* Tested against the very rect just registered as this gap's hit, in the
     * same loop iteration — so the hint cannot appear anywhere the click would
     * not land, without having to trust a lookup to agree. */
    if (a->ptr_x < gapr.x || a->ptr_x >= gapr.x + gapr.w || a->ptr_y < gapr.y ||
        a->ptr_y >= gapr.y + gapr.h)
      return;
    /* Arm on dwell, like the split guide: crossing a gap on the way to a pane
     * is the most ordinary mouse movement there is. */
    if (now_ms_() - a->ptr_still_since < CFG.hover_delay_ms) return;
  }

  uint16_t attrs = active ? ATTR_BOLD : 0;

  /* An arrow in the middle of the line, naming the verb: the dots say this is
   * a handle, the arrow says what pulling it does. It points along the axis the
   * boundary *moves*, not the one it lies on — a divider between two columns is
   * drawn vertically and travels sideways, and the useful half of that is the
   * travelling. Always bold: it is the one cell meant to be read.
   *
   * Double arrows rather than U+2194/U+2195, which carry emoji presentation and
   * are widely drawn double-width; screen_text books a chrome cell as one, so a
   * glyph that drew as two would shift the row. They also happen to rhyme with
   * the doubled line the active state uses. */
  if (split->dir == SPLIT_COLS) {
    uint16_t x = (uint16_t)(gapr.x + gapr.w / 2);
    for (uint16_t y = gapr.y; y < gapr.y + gapr.h; y++)
      if (edge_owns(s, x, y))
        screen_text(s, x, y, active ? "\u2551" : "\u250a", RESIZE_C, NO_COLOR,
                    attrs);
    uint16_t ay = (uint16_t)(gapr.y + gapr.h / 2);
    if (edge_owns(s, x, ay))
      screen_text(s, x, ay, "\u21d4", RESIZE_C, NO_COLOR, ATTR_BOLD);
  } else {
    uint16_t y = (uint16_t)(gapr.y + gapr.h / 2);
    for (uint16_t x = gapr.x; x < gapr.x + gapr.w; x++)
      if (edge_owns(s, x, y))
        screen_text(s, x, y, active ? "\u2550" : "\u2508", RESIZE_C, NO_COLOR,
                    attrs);
    uint16_t ax = (uint16_t)(gapr.x + gapr.w / 2);
    if (edge_owns(s, ax, y))
      screen_text(s, ax, y, "\u21d5", RESIZE_C, NO_COLOR, ATTR_BOLD);
  }
}

void draw_node(app_t *a, screen_t *s, node_t *n) {
  if (n->collapsed) {
    draw_collapsed(a, s, n);
    return;
  }
  if (n->kind == NODE_LEAF) {
    /* A float is painted by draw_floats, after everything tiled, so its
     * cells and its hits go on top. A *collapsed* float took the branch
     * above: in a flattened tab it is a row like everyone else. */
    if (n->floating) return;
    struct draw d = {a, s};
    draw_cb(n, &d);
    return;
  }

  /* The gap between two children is the boundary you can drag. In classic
   * layouts it is drawn as nothing; compact draws the divider line through it
   * (draw_compact_lines). Either way it is a real target, derived from the
   * rects the children were just given rather than recomputed from the
   * config, and registered *before* the children so that a compact pane's
   * title and buttons — which live on this very line — win their own cells.
   * The hover hint is painted by draw_resize_hints once every pane has
   * claimed what is its. */
  for (size_t i = 0; i + 1 < n->nkids; i++) {
    rect_t gapr;
    if (!gap_rect(n, i, &gapr)) continue;
    char action[48];
    snprintf(action, sizeof action, "edge:%u:%zu", n->id, i);
    hit_add(&s->hits, gapr.x, gapr.y, gapr.w, gapr.h, action);
  }

  for (size_t i = 0; i < n->nkids; i++) draw_node(a, s, n->kids[i]);
}

/* The hover hints for every boundary, painted after the panes so the
 * ownership question each cell asks (`edge_owns`) is answered by the
 * finished hit list. */
void draw_resize_hints(app_t *a, screen_t *s) {
  if (!a->ntabs || !cur(a)->root) return;
  struct gapinfo g[64];
  size_t n = collect_gaps(cur(a)->root, g, 64, 0);
  for (size_t i = 0; i < n; i++)
    draw_resize_hint(a, s, g[i].sp, g[i].i, g[i].r);
}

/* The compact mode's lines, drawn before the panes so their titles land on
 * top: one frame ring round the tab area, a divider through every gap — each
 * extended one stroke into whatever perpendicular line it meets, which is
 * what makes the junctions — and the focused pane's ring re-stroked in the
 * frame colour, junction glyphs included, so focus reads off the lines the
 * way it always has. */
void draw_compact_lines(app_t *a, screen_t *s) {
  if (!CFG.compact || !a->ntabs || !cur(a)->root) return;
  if (a->flattened || cur(a)->zoom) return;
  rect_t ar = app_tab_area(a);
  if (!ar.x || !ar.y) return; /* no room for a ring: no lines to share */
  stroke_ring(s, ar, FRAME_IDLE, 0, true);

  /* The line between the tree and the minimised bar: the bottom panes'
   * shared border, on the row the layout reserved for it (a compact pane
   * owns no border cells, so without this row the chips sat directly on the
   * panes' content). Drawn before the divider end-extensions, so a vertical
   * divider from above ends into it as a ┴ the same way it meets the ring,
   * and re-strokable by a focused bottom pane like any shared line. */
  rect_t bar = cur(a)->min_bar;
  if (bar.h) {
    uint16_t ly = (uint16_t)(bar.y - 1);
    uint16_t x0 = (uint16_t)(ar.x - 1), x1 = (uint16_t)(ar.x + ar.w);
    for (uint16_t x = x0; x <= x1; x++)
      stroke(s, x, ly, (uint8_t)((x > x0 ? BX_L : 0) | (x < x1 ? BX_R : 0)),
             FRAME_IDLE, 0, true);
  }

  /* The dividers' own cells first, their end-extensions after: an end only
   * ever joins a line that is already there — the ring, or a perpendicular
   * divider — which is what makes the junction glyphs, and what keeps a
   * divider that stops short (at the minimised bar's rows) from leaving a
   * stump in cells that hold no line. */
  struct gapinfo g[64];
  size_t n = collect_gaps(cur(a)->root, g, 64, 0);
  for (size_t i = 0; i < n; i++) {
    rect_t r = g[i].r;
    if (g[i].sp->dir == SPLIT_COLS)
      for (uint16_t y = r.y; y < r.y + r.h; y++)
        stroke(s, r.x, y, BX_U | BX_D, FRAME_IDLE, 0, true);
    else
      for (uint16_t x = r.x; x < r.x + r.w; x++)
        stroke(s, x, r.y, BX_L | BX_R, FRAME_IDLE, 0, true);
  }
  for (size_t i = 0; i < n; i++) {
    rect_t r = g[i].r;
    if (g[i].sp->dir == SPLIT_COLS) {
      if (r.y) stroke(s, r.x, (uint16_t)(r.y - 1), BX_D, FRAME_IDLE, 0, false);
      stroke(s, r.x, (uint16_t)(r.y + r.h), BX_U, FRAME_IDLE, 0, false);
    } else {
      if (r.x) stroke(s, (uint16_t)(r.x - 1), r.y, BX_R, FRAME_IDLE, 0, false);
      stroke(s, (uint16_t)(r.x + r.w), r.y, BX_L, FRAME_IDLE, 0, false);
    }
  }

  node_t *f = cur(a)->focus;
  if (f && f->kind == NODE_LEAF && !f->floating && !f->minimized &&
      !f->hidden && !f->collapsed && f->rect.x && f->rect.y)
    stroke_ring(s, f->rect, FRAME_FOCUS, 0, false);
}

/* The cell of shade a float casts on whatever it covers: `gap_aspect`
 * columns beside and one row below, offset so the light reads as coming from
 * the top left. The same dim pass the scrim is — a shadow is a colour pass
 * with everything in its rects — run before the float itself is painted, so
 * it falls on the composited cells underneath, lower floats included. The
 * two rects meet without overlapping, because a corner dimmed twice reads as
 * a stain rather than a shadow. */
static void cast_shadow(app_t *a, screen_t *s, rect_t r) {
  if (!CFG.float_shadow) return;
  shader_t dim;
  if (!shader_make(&dim, "dim", (color_t){0}, CFG.float_shadow)) return;
  shade_ctx_t base = {
      .now_ms = now_ms_(),
      .default_fg = CFG.default_fg,
      .default_bg = CFG.default_bg,
  };
  uint16_t off = CFG.gap_aspect ? CFG.gap_aspect : 2;
  shade_apply(s, &dim, 1,
              (rect_t){(uint16_t)(r.x + r.w), (uint16_t)(r.y + 1), off,
                       (uint16_t)(r.h - 1)},
              NULL, &base);
  shade_apply(s, &dim, 1,
              (rect_t){(uint16_t)(r.x + off), (uint16_t)(r.y + r.h), r.w, 1},
              NULL, &base);
}

/* The floating panes, over everything tiled and under the modals.
 *
 * Painted in ascending raise order, so the hit list — searched backwards —
 * resolves an overlap to the float you can see. The z-order and the click
 * order are the same list, which is the "one geometry" rule doing the work:
 * there is no routing code to disagree with the paint.
 *
 * Each float is drawn by the same draw_cb as a tiled pane: same frame, same
 * buttons, same shader passes. What differs is when, which is the whole
 * feature. */
void draw_floats(app_t *a, screen_t *s) {
  node_t *fl[64];
  size_t nf = collect_floating(cur(a)->root, fl, 64, 0);
  /* Insertion sort by raise stamp: n is small and the order is nearly
   * stable frame to frame. */
  for (size_t i = 1; i < nf; i++) {
    node_t *k = fl[i];
    size_t j = i;
    while (j > 0 && fl[j - 1]->raised > k->raised) {
      fl[j] = fl[j - 1];
      j--;
    }
    fl[j] = k;
  }
  for (size_t i = 0; i < nf; i++) {
    node_t *n = fl[i];
    /* A flattened tab listed it as a row, and a zoomed tab hid it: either
     * way this pass has nothing to add. */
    if (n->collapsed || n->hidden) continue;
    /* The cursor a tiled pane parked under this float must not glow through
     * it. Its own cursor is set by its own compose below, when focused. */
    if (s->cursor_visible && s->cursor_x >= n->rect.x &&
        s->cursor_x < n->rect.x + n->rect.w && s->cursor_y >= n->rect.y &&
        s->cursor_y < n->rect.y + n->rect.h)
      s->cursor_visible = false;
    cast_shadow(a, s, n->rect);
    struct draw d = {a, s};
    draw_cb(n, &d);
  }
}

/* One live pane from each tab, not a new tab or copies of their PTYs. The
 * gallery borrows only geometry: each tab keeps its focused node and the
 * session keeps its current tab until the user explicitly enters a tile. */
void draw_gallery(app_t *a, screen_t *s) {
  size_t selected = a->cur;
  for (size_t i = 0; i < a->ntabs; i++)
    if (a->tabs[i].id == a->gallery_tab) {
      selected = i;
      break;
    }
  a->gallery_tab = a->tabs[selected].id; /* selected tab may have closed */
  size_t cap = gallery_capacity(a);
  size_t start = selected / cap * cap;
  bool cursor = false;
  uint16_t cursor_x = 0, cursor_y = 0;
  for (size_t i = start; i < a->ntabs && i - start < cap; i++) {
    tab_t *tab = &a->tabs[i];
    node_t *n = tab->focus;
    if (!n || !n->pane) continue;
    rect_t r = gallery_rect(a, i - start);
    if (!r.w || !r.h) continue;
    bool selected_tile = i == selected;
    color_t fg = selected_tile ? FRAME_FOCUS : FRAME_IDLE;
    n->rect = r;
    uint16_t border = r.w >= 3 && r.h >= 3 ? 1 : 0;
    n->content =
        (rect_t){(uint16_t)(r.x + border), (uint16_t)(r.y + border),
                 (uint16_t)(r.w - 2 * border), (uint16_t)(r.h - 2 * border)};
    pane_resize(n->pane, n->content.w, n->content.h);
    if (border) {
      for (uint16_t x = r.x; x < r.x + r.w; x++) {
        screen_text(s, x, r.y,
                    x == r.x             ? "┌"
                    : x == r.x + r.w - 1 ? "┐"
                                         : "─",
                    fg, NO_COLOR, 0);
        screen_text(s, x, (uint16_t)(r.y + r.h - 1),
                    x == r.x             ? "└"
                    : x == r.x + r.w - 1 ? "┘"
                                         : "─",
                    fg, NO_COLOR, 0);
      }
      for (uint16_t y = (uint16_t)(r.y + 1); y < r.y + r.h - 1; y++) {
        screen_text(s, r.x, y, "│", fg, NO_COLOR, 0);
        screen_text(s, (uint16_t)(r.x + r.w - 1), y, "│", fg, NO_COLOR, 0);
      }
      char title[128];
      const char *name = tab->name[0] ? tab->name : pane_title(n->pane);
      snprintf(title, sizeof title, " %zu: %s ", i + 1, name ? name : "");
      /* Widths are cells, not UTF-8 bytes; never cut a multibyte glyph. */
      while (title[0] && cells(title) > r.w - 2) {
        size_t end = strlen(title);
        do end--;
        while (end && ((unsigned char)title[end] & 0xc0) == 0x80);
        title[end] = 0;
      }
      screen_text(s, (uint16_t)(r.x + 1), r.y, title, fg, NO_COLOR,
                  selected_tile ? ATTR_BOLD : 0);
    }
    pane_compose(n->pane, s, n->content.x, n->content.y, selected_tile);
    if (selected_tile) {
      cursor = s->cursor_visible;
      cursor_x = s->cursor_x;
      cursor_y = s->cursor_y;
    }
    char action[48];
    snprintf(action, sizeof action, "gallery:%u", tab->id);
    hit_add(&s->hits, r.x, r.y, r.w, r.h, action);
  }
  s->cursor_visible = cursor;
  s->cursor_x = cursor_x;
  s->cursor_y = cursor_y;
  draw_status_line(a, s);
}

/* ---- kitty graphics ------------------------------------------------------ */

struct gfx_ctx {
  app_t *a;
  graphics_t *out;
  node_t *leaf;
  rect_t viewport;
  /* The float rects drawn over this leaf's cells: every visible float for a
   * tiled pane, the higher-raised ones for a float. A placement is clipped
   * against them below, because kitty images are drawn by the client's
   * terminal *after* the cell diff — left alone, a picture in a tiled pane
   * paints straight over the float covering it. */
  const rect_t *occ;
  size_t nocc;
};

/* Crop one canonical placement to an attached client's viewport, then move it
 * into that client's coordinates. Kitty's c=/r= scale and source rectangle
 * make this more than clipping four integers: losing cells must lose the
 * corresponding source pixels, or the image is squeezed rather than cropped. */
static void gfx_place_view(graphics_t *out, gfx_req_t r, rect_t v) {
  uint32_t x1 = (uint32_t)r.col + r.cols;
  uint32_t y1 = (uint32_t)r.row + r.rows;
  uint32_t vx1 = (uint32_t)v.x + v.w;
  uint32_t vy1 = (uint32_t)v.y + v.h;
  if (x1 <= v.x || r.col >= vx1 || y1 <= v.y || r.row >= vy1) return;

  if (r.col < v.x) {
    uint16_t old = r.cols, cut = (uint16_t)(v.x - r.col);
    if (r.scale_cols) {
      uint32_t drop = old ? (uint32_t)((uint64_t)r.sw * cut / old) : 0;
      r.sx += drop;
      r.sw -= drop;
    } else {
      uint32_t px = (uint32_t)cut * r.cell_px_w;
      px = px > r.x_off ? px - r.x_off : 0;
      r.x_off = 0;
      uint32_t drop = px < r.sw ? px : r.sw;
      r.sx += drop;
      r.sw -= drop;
    }
    r.col = v.x;
    r.cols = (uint16_t)(old - cut);
  }
  if (r.row < v.y) {
    uint16_t old = r.rows, cut = (uint16_t)(v.y - r.row);
    if (r.scale_rows) {
      uint32_t drop = old ? (uint32_t)((uint64_t)r.sh * cut / old) : 0;
      r.sy += drop;
      r.sh -= drop;
    } else {
      uint32_t px = (uint32_t)cut * r.cell_px_h;
      px = px > r.y_off ? px - r.y_off : 0;
      r.y_off = 0;
      uint32_t drop = px < r.sh ? px : r.sh;
      r.sy += drop;
      r.sh -= drop;
    }
    r.row = v.y;
    r.rows = (uint16_t)(old - cut);
  }
  if ((uint32_t)r.col + r.cols > vx1) {
    uint16_t old = r.cols, keep = (uint16_t)(vx1 - r.col);
    if (r.scale_cols)
      r.sw = old ? (uint32_t)((uint64_t)r.sw * keep / old) : 0;
    else {
      uint32_t px = (uint32_t)keep * r.cell_px_w;
      px = px > r.x_off ? px - r.x_off : 0;
      if (r.sw > px) r.sw = px;
    }
    r.cols = keep;
  }
  if ((uint32_t)r.row + r.rows > vy1) {
    uint16_t old = r.rows, keep = (uint16_t)(vy1 - r.row);
    if (r.scale_rows)
      r.sh = old ? (uint32_t)((uint64_t)r.sh * keep / old) : 0;
    else {
      uint32_t px = (uint32_t)keep * r.cell_px_h;
      px = px > r.y_off ? px - r.y_off : 0;
      if (r.sh > px) r.sh = px;
    }
    r.rows = keep;
  }
  /* Keep the old emitter's representability rule: a very small source scaled
   * over many cells can round a cropped source extent to zero, but it is still
   * a live placement and must not disappear from the model. */
  if (!r.cols || !r.rows) return;
  if (r.scale_cols) r.scale_cols = r.cols;
  if (r.scale_rows) r.scale_rows = r.rows;
  r.col = (uint16_t)(r.col - v.x);
  r.row = (uint16_t)(r.row - v.y);
  gfx_place(out, &r);
}

/* The most rectangles one image is cut into. One float leaves at most four
 * pieces, so this is two floats' worth; past it the image is dropped rather
 * than shredded, which is what the old emitter did for every cut. */
#define GFX_MAX_PIECES 8

/* What is left of `r` once the occluders are taken out of it, as rectangles.
 * Zero when nothing is left, or when saying it would take more than `max`. */
static size_t rect_subtract(rect_t r, const rect_t *occ, size_t nocc,
                            rect_t *out, size_t max) {
  if (!r.w || !r.h) return 0;
  if (max > GFX_MAX_PIECES) max = GFX_MAX_PIECES; /* `next` below is that big */
  size_t n = 0;
  out[n++] = r;
  for (size_t i = 0; i < nocc; i++) {
    rect_t next[GFX_MAX_PIECES];
    size_t m = 0;
    for (size_t j = 0; j < n; j++) {
      int px0 = out[j].x, py0 = out[j].y;
      int px1 = px0 + out[j].w, py1 = py0 + out[j].h;
      int ox0 = occ[i].x, oy0 = occ[i].y;
      int ox1 = ox0 + occ[i].w, oy1 = oy0 + occ[i].h;
      if (ox1 <= px0 || ox0 >= px1 || oy1 <= py0 || oy0 >= py1) {
        if (m == max) return 0;
        next[m++] = out[j];
        continue;
      }
      int cx0 = ox0 > px0 ? ox0 : px0, cx1 = ox1 < px1 ? ox1 : px1;
      int cy0 = oy0 > py0 ? oy0 : py0, cy1 = oy1 < py1 ? oy1 : py1;
      /* The strips around the covered part: the full width above and below
       * it, and what is beside it between those two. Four at most, and each
       * of them empty when the cover reaches that edge. */
      const int strips[4][4] = {
          {px0, py0, px1, cy0},
          {px0, cy1, px1, py1},
          {px0, cy0, cx0, cy1},
          {cx1, cy0, px1, cy1},
      };
      for (size_t k = 0; k < 4; k++) {
        int x0 = strips[k][0], y0 = strips[k][1];
        int x1 = strips[k][2], y1 = strips[k][3];
        if (x1 <= x0 || y1 <= y0) continue;
        if (m == max) return 0;
        next[m++] = (rect_t){(uint16_t)x0, (uint16_t)y0, (uint16_t)(x1 - x0),
                             (uint16_t)(y1 - y0)};
      }
    }
    memcpy(out, next, m * sizeof *out);
    n = m;
    if (!n) return 0;
  }
  return n;
}

/* One axis of one piece: the source rectangle for the `n` cells that start
 * `d` cells into a placement `total` cells wide, and the offset the piece
 * begins at inside its own first cell.
 *
 * Scaled and natural are different sums, for the reason the pane-edge crop
 * gives: with c=/r= a cell is worth source/cells pixels, and at natural size
 * a cell is worth its own pixels -- measured from where the image starts,
 * which is `off` into the first cell and nowhere else. */
static void axis_crop(bool scaled, uint16_t total, uint16_t d, uint16_t n,
                      uint32_t cell_px, uint32_t *src, uint32_t *len,
                      uint32_t *off) {
  if (!total || !n) return;
  if (scaled) {
    uint32_t s0 = (uint32_t)((uint64_t)*len * d / total);
    uint32_t s1 = (uint32_t)((uint64_t)*len * (d + n) / total);
    /* A piece so narrow its share of the source rounds to nothing still
     * shows something: give it the pixel it is inside. Saying 0 would be
     * worse than wrong -- w=0 on the wire means "the whole image". */
    if (s1 == s0 && s0 < *len) s1 = s0 + 1;
    *src += s0;
    *len = s1 - s0;
    /* Scaling does not move where the image starts inside its first cell,
     * so the first piece keeps that offset and a later one starts on a cell
     * boundary by construction. */
    if (d) *off = 0;
    return;
  }
  uint32_t edge = (uint32_t)d * cell_px;
  uint32_t skip = d ? (edge > *off ? edge - *off : 0) : 0;
  if (skip > *len) skip = *len;
  uint32_t keep = d ? 0 : *off;
  *src += skip;
  *len -= skip;
  *off = keep;
  /* Bound the far side by cells only when the cut is interior -- a piece
   * that reaches the placement's last cell keeps everything that remains.
   * `cell_px` is pixels-per-cell derived from the placement itself
   * (pixel_width / grid_cols, floored, the grid including the cell the
   * sub-cell offset spills into), so it is a shade small, and clamping the
   * whole placement by it shaved the source rect by up to a cell -- by a
   * different amount each frame for anything moving sub-cell, which made a
   * smooth bounce shimmer. The far edge of the image needs no cell
   * arithmetic at all: it is where the source runs out. */
  if (d + n < total) {
    uint32_t avail = (uint32_t)n * cell_px;
    avail = avail > keep ? avail - keep : 0;
    if (*len > avail) *len = avail;
  }
}

static void gfx_from_pane(pane_t *p, const pane_gfx_t *g, void *ud) {
  struct gfx_ctx *c = ud;
  node_t *leaf = c->leaf;

  /* Pane-local viewport cells become screen cells, and anything hanging over
   * the pane's edge is cropped by asking for fewer columns and rows — the
   * only clipping the protocol lets us do without knowing the client's cell
   * size in pixels. */
  if (g->col >= leaf->content.w || g->row >= leaf->content.h) return;
  uint16_t cols = g->cols, rows = g->rows;
  uint32_t sw = g->sw, sh = g->sh;
  /* Cropping means moving the source rectangle, and how much source a lost
   * cell is worth depends on whether the image is being scaled:
   *
   *   natural size  one source pixel is one screen pixel, so the crop is the
   *                 screen pixels the pane has left -- measured from where
   *                 the image starts, which is `x_off` into its first cell
   *                 and not at the cell's edge. Cropping by whole cells alone
   *                 let an offset image hang up to a cell over the border.
   *   scaled        the program asked for c=/r=, so a cell is worth
   *                 source/cells pixels and the crop is proportional. Taking
   *                 screen pixels off a scaled image would crop far too much
   *                 -- a 4px image across 40 cells loses its whole self. */
  if (g->col + cols > leaf->content.w) {
    uint16_t avail = (uint16_t)(leaf->content.w - g->col);
    if (g->req_cols) {
      sw = cols ? (uint32_t)((uint64_t)sw * avail / cols) : sw;
    } else {
      uint32_t px = (uint32_t)avail * g->cell_px_w;
      px = px > g->x_off ? px - g->x_off : 0;
      if (sw > px) sw = px;
    }
    cols = avail;
  }
  if (g->row + rows > leaf->content.h) {
    uint16_t avail = (uint16_t)(leaf->content.h - g->row);
    if (g->req_rows) {
      sh = rows ? (uint32_t)((uint64_t)sh * avail / rows) : sh;
    } else {
      uint32_t px = (uint32_t)avail * g->cell_px_h;
      px = px > g->y_off ? px - g->y_off : 0;
      if (sh > px) sh = px;
    }
    rows = avail;
  }
  if (!cols || !rows) return;

  /* The floats above this pane. The cell compositor gets occlusion free from
   * paint order; placements are sent after the diff and get it from this:
   * what is left of the image once the floats above it are taken away.
   *
   * That remainder is not always one rectangle -- a float across the middle
   * of an image leaves two, a float in a corner leaves two, a float wholly
   * inside it leaves four -- and a placement is one rectangle. So the
   * remainder is cut into rectangles and each one is placed in its own
   * right, which is a shape the protocol does have. It used to be suppressed
   * instead, on the grounds that an L is not a rect: the whole image vanished
   * the moment a floating pane crossed it, on the terminal and in anything
   * mirroring it, and came back when the float moved off. */
  rect_t whole = {(uint16_t)(leaf->content.x + g->col),
                  (uint16_t)(leaf->content.y + g->row), cols, rows};
  rect_t vis[GFX_MAX_PIECES];
  size_t nvis = rect_subtract(whole, c->occ, c->nocc, vis, GFX_MAX_PIECES);
  for (size_t i = 0; i < nvis; i++) {
    /* Where the piece starts inside the placement, in cells, is all the
     * source rectangle needs -- the pane-edge arithmetic again, aimed at a
     * cut that can be on any side now. */
    uint32_t psx = g->sx, psy = g->sy, psw = sw, psh = sh;
    uint32_t pxo = g->x_off, pyo = g->y_off;
    axis_crop(g->req_cols != 0, cols, (uint16_t)(vis[i].x - whole.x), vis[i].w,
              g->cell_px_w, &psx, &psw, &pxo);
    axis_crop(g->req_rows != 0, rows, (uint16_t)(vis[i].y - whole.y), vis[i].h,
              g->cell_px_h, &psy, &psh, &pyo);
    /* A cut piece whose source came out empty is cells the image never
     * reaches: place nothing there. The uncut placement is exempt -- the
     * pane-edge crop can leave sw or sh at 0 meaning "the rest of it", which
     * is what it has always sent. */
    bool cut = vis[i].x != whole.x || vis[i].y != whole.y ||
               vis[i].w != whole.w || vis[i].h != whole.h;
    if (cut && (!psw || !psh)) continue;
    gfx_place_view(c->out,
                   (gfx_req_t){
                       .pane = leaf->id,
                       .src_id = g->image_id,
                       .gen = g->generation,
                       .place_id = g->place_id,
                       .piece = (uint16_t)i,
                       .col = vis[i].x,
                       .row = vis[i].y,
                       .cols = vis[i].w,
                       .rows = vis[i].h,
                       .x_off = pxo,
                       .y_off = pyo,
                       /* Zero when the program never asked to scale; when it
                        * did, the piece scales into the cells it covers. */
                       .scale_cols = g->req_cols ? vis[i].w : 0,
                       .scale_rows = g->req_rows ? vis[i].h : 0,
                       .sx = psx,
                       .sy = psy,
                       .sw = psw,
                       .sh = psh,
                       .px_w = g->src_w,
                       .px_h = g->src_h,
                       .cell_px_w = g->cell_px_w,
                       .cell_px_h = g->cell_px_h,
                       .format = g->format,
                       .compression = g->compression,
                       .data = g->data,
                       .data_len = g->data_len,
                   },
                   c->viewport);
  }
}

/* One frame's worth of "what covers what": the visible floats, so every
 * leaf's placements can be clipped by the ones above it. */
struct gfx_walk {
  app_t *a;
  graphics_t *out;
  rect_t viewport;
  rect_t occ[64];
  uint32_t raised[64];
  size_t n;
};

static void gfx_leaf_cb(node_t *n, void *ud) {
  struct gfx_walk *w = ud;
  if (n->hidden || n->collapsed) return; /* not drawn: images included */
  /* Above this leaf: every float for a tiled pane, the higher-raised for a
   * float — the same order draw_floats paints in, so an image is clipped by
   * exactly what its cells are covered by. Then the frame's overlays, which
   * are above the floats too: the cheatsheet, a toast, the splash. They are
   * drawn as cells and a placement is not, so without this the terminal puts
   * the picture back over the top of them -- the cheatsheet appearing under
   * an image is what asked for this. */
  rect_t occ[64 + APP_MAX_OVERLAYS];
  size_t k = 0;
  for (size_t i = 0; i < w->n; i++)
    if (!n->floating || w->raised[i] > n->raised) occ[k++] = w->occ[i];
  for (size_t i = 0; i < w->a->noverlays; i++) occ[k++] = w->a->overlays[i];
  struct gfx_ctx ctx = {.a = w->a,
                        .out = w->out,
                        .leaf = n,
                        .viewport = w->viewport,
                        .occ = occ,
                        .nocc = k};
  pane_graphics(n->pane, gfx_from_pane, &ctx);
}

/* Walk the visible tab's panes and produce the bytes the client's terminal
 * needs this frame. Borrowed until the next call. */
const char *app_graphics_view(app_t *a, graphics_t *state, uint16_t x,
                              uint16_t y, uint16_t cols, uint16_t rows,
                              size_t *len) {
  gfx_begin(state);
  if (a->gallery) {
    /* The gallery composes a different pane per tab. Its images use the
     * same pane-local crop and viewport conversion as a normal tiled pane. */
    size_t selected = a->cur;
    for (size_t i = 0; i < a->ntabs; i++)
      if (a->tabs[i].id == a->gallery_tab) {
        selected = i;
        break;
      }
    size_t cap = gallery_capacity(a), start = selected / cap * cap;
    for (size_t i = start; i < a->ntabs && i - start < cap; i++) {
      node_t *n = a->tabs[i].focus;
      if (!n || !n->pane) continue;
      struct gfx_ctx ctx = {.a = a,
                            .out = state,
                            .leaf = n,
                            .viewport = (rect_t){x, y, cols, rows}};
      pane_graphics(n->pane, gfx_from_pane, &ctx);
    }
  } else if (a->ntabs && cur(a)->root) {
    struct gfx_walk w = {
        .a = a, .out = state, .viewport = (rect_t){x, y, cols, rows}};
    node_t *fl[64];
    size_t nf = collect_floating(cur(a)->root, fl, 64, 0);
    for (size_t i = 0; i < nf && w.n < 64; i++) {
      if (fl[i]->hidden || fl[i]->collapsed) continue;
      w.occ[w.n] = fl[i]->rect;
      w.raised[w.n++] = fl[i]->raised;
    }
    walk(cur(a)->root, gfx_leaf_cb, &w);
  }
  return gfx_flush(state, len);
}

const char *app_graphics(app_t *a, size_t *len) {
  return app_graphics_view(a, a->gfx, 0, 0, a->cols, a->rows, len);
}

void app_graphics_reset(app_t *a) { gfx_reset(a->gfx); }

void app_graphics_view_repaint(graphics_t *state) { gfx_repaint(state); }

void app_graphics_commit(app_t *a, bool delivered) {
  gfx_commit(a->gfx, delivered);
}

void app_graphics_view_commit(graphics_t *state, bool delivered) {
  gfx_commit(state, delivered);
}

char *app_graphics_json(app_t *a) {
  size_t len = 0;
  app_graphics(a, &len); /* refresh the model; the bytes are the caller's job */
  const gfx_place_t *places = NULL;
  size_t n = gfx_placements(a->gfx, &places);
  json_t j;
  json_init(&j);
  json_arr_open(&j, NULL);
  for (size_t i = 0; i < n; i++) {
    json_obj_open(&j, NULL);
    json_int(&j, "image", places[i].out_id);
    json_int(&j, "placement", places[i].place_id);
    /* Which rectangle of that placement: a float lying across an image
     * leaves more than one, and they are only told apart by this. */
    json_int(&j, "piece", places[i].piece);
    json_int(&j, "x", places[i].col);
    json_int(&j, "y", places[i].row);
    json_int(&j, "cols", places[i].cols);
    json_int(&j, "rows", places[i].rows);
    /* Reported so a test can see sub-cell motion, which is otherwise only
     * visible as "the picture moves smoothly" on somebody's screen. */
    json_int(&j, "x_off", places[i].x_off);
    json_int(&j, "y_off", places[i].y_off);
    json_obj_close(&j);
  }
  json_arr_close(&j);
  return j.buf;
}

/* ---- the splash ---------------------------------------------------------- *
 *
 * The logo, briefly, centered over everything, when a client attaches: a
 * greeting, and a two-second advertisement for what the shader pass can do.
 * Which effect it wears is picked by the splash's own timestamp, so every
 * attach looks a little different without anybody keeping a counter. Any key
 * or click ends it (app_event), and the pass machinery is exactly the one
 * panes use -- same expressions, same clock, same cache. */

#include "logo.h" /* generated from logo.txt; see the Makefile */

typedef struct {
  const char *kind; /* tint or dim: colour it, or carve it */
  uint32_t rgb;     /* the colour, spelled 0xrrggbb; unused by dim */
  const char *amount;
} splash_pass_t;

/* A splash effect is a *chain*, because one tint is one colour and a greeting
 * in a single hue is a screensaver from a sadder time: phase-shifted passes
 * mix per cell, which is how a fixed-colour pass machinery does rainbows.
 * The colours are literal and loud on purpose -- this is the one place that
 * does not defer to the theme, because it is branding wearing a demo, not
 * chrome.
 *
 * Every pass runs on the foreground only. The logo is half-block art, so its
 * visible pixels *are* the foreground and the notches are the terminal's own
 * background -- and a pass that painted backgrounds turned the art into a
 * slab with a logo-shaped hole. Foreground-only also keeps the cleared
 * backdrop dark for free: a blank cell has no glyph for a colour to land on. */
#define SPLASH_CHAIN 4
typedef struct {
  splash_pass_t p[SPLASH_CHAIN];
} splash_fx_t;

/* Every entry reads `t` or `since`, deliberately: an animated splash keeps
 * the frame clock only while it is on screen (note_animation), and a still
 * one would just be a logo. `since` here is milliseconds since the splash
 * began, so one-shot effects can sweep exactly once. */
static const splash_fx_t SPLASH_FX[] = {
    /* spectrum: rainbow bands rolling across the glyphs */
    {{{"tint", 0xff2d95, "128 + sin(x * 9 - t / 3) / 2"},
      {"tint", 0x00e5ff, "128 + sin(x * 9 - t / 3 + 120) / 2"},
      {"tint", 0xffd400, "128 + sin(x * 9 - t / 3 + 240) / 2"}}},
    /* plasma: two interference patterns in clashing hues */
    {{{"tint", 0xff2d95,
       "128 + sin(x * 21 + t / 4) / 4 + sin(y * 47 - t / 6) / 4"},
      {"tint", 0x2de5ff,
       "128 + sin(x * 17 - t / 5) / 4 + sin(y * 61 + t / 7) / 4"}}},
    /* fire: heat rising through the glyphs */
    {{{"tint", 0xff3b00, "clamp(y * 34 + sin(x * 53 + t / 3) / 6, 0, 255)"},
      {"tint", 0xffc400,
       "max(0, (y - rows / 2) * 40 + sin(x * 97 - t / 2) / 5)"}}},
    /* rings: rainbow ripples spreading from the middle */
    {{{"tint", 0x7a5cff,
       "128 + sin(dist(x, y, cols / 2, rows / 2) * 55 - t / 2) / 2"},
      {"tint", 0x00ffa8,
       "128 + sin(dist(x, y, cols / 2, rows / 2) * 55 - t / 2 + 120) / 2"},
      {"tint", 0xff2d95,
       "128 + sin(dist(x, y, cols / 2, rows / 2) * 55 - t / 2 + 240) / 2"}}},
    /* glitch: a left-to-right reveal under two colours of static */
    {{{"tint", 0x00e5ff, "((x * 31 + y * 83 + (t / 70) * 47) % 89 < 9) * 255"},
      {"tint", 0xff2d95, "((x * 53 + y * 29 + (t / 90) * 31) % 97 < 9) * 255"},
      {"dim", 0, "(x * 500 > since * cols) * 255"}}},
    /* aurora: slow curtains of green and violet drifting over cyan */
    {{{"tint", 0x19ff8c,
       "128 + sin(x * 13 + sin(y * 40 + t / 9) / 8 + t / 6) / 2"},
      {"tint", 0x8c5cff, "128 + sin(x * 11 - t / 8 + 90) / 3"},
      {"tint", 0x00d0ff, "max(0, sin(x * 7 + t / 5) / 2)"}}},
};
#define NSPLASH_FX (sizeof SPLASH_FX / sizeof *SPLASH_FX)

/* ---- the particle engine ------------------------------------------------- *
 *
 * Every non-space glyph of the logo is a particle that flies to its cell over
 * the first two fifths of splash_ms, then *is* the logo for the rest. There
 * is deliberately no particle state anywhere: a particle's position is a pure
 * function of (target, elapsed, seed), recomputed every frame like the layout
 * and the pane states and for the same reason -- physics that is stored can
 * drift, physics that is derived cannot. The seed is the splash timestamp, so
 * every attach flies differently and a single splash is coherent frame to
 * frame; a per-particle hash of it staggers departures and scatters spawns. */

typedef struct {
  int tx, ty;    /* target, in screen cells */
  char glyph[8]; /* one UTF-8 cluster */
} splash_p_t;
#define SPLASH_P_MAX 512

/* The logo as particles, re-derived per frame: ~300 tiny copies against a
 * struct someone has to keep in sync with logo.txt is no contest. */
static size_t splash_particles(splash_p_t *out, int x0, int y0) {
  size_t n = 0, nlines = sizeof LOGO / sizeof *LOGO;
  for (size_t ly = 0; ly < nlines; ly++) {
    const char *sline = LOGO[ly];
    int cx = 0;
    for (size_t off = 0; sline[off] && n < SPLASH_P_MAX; cx++) {
      unsigned char lead = (unsigned char)sline[off];
      size_t len = lead < 0x80 ? 1 : lead < 0xE0 ? 2 : lead < 0xF0 ? 3 : 4;
      if (sline[off] != ' ') {
        out[n].tx = x0 + cx;
        out[n].ty = y0 + (int)ly;
        memcpy(out[n].glyph, sline + off, len);
        out[n].glyph[len] = 0;
        n++;
      }
      off += len;
    }
  }
  return n;
}

/* Ease-out cubic in 0..256 fixed point: fast off the line, gentle landing. */
static int splash_ease(int p8) {
  int q = 256 - p8;
  return 256 - q * q / 256 * q / 256;
}

/* This particle's progress, 0..256. `delay` (0..255) eats the front of the
 * window and the remainder is rescaled, so stragglers still land exactly at
 * the end -- an assembly that is only mostly assembled reads as a bug. */
static int splash_p8(int64_t since, int asm_ms, int delay) {
  if (asm_ms <= 0) return 256;
  int p = (int)(since * 256 / asm_ms);
  if (p >= 256) return 256;
  if (delay > 224) delay = 224;
  p = (p - delay) * 256 / (256 - delay);
  return p < 0 ? 0 : p > 256 ? 256 : p;
}

/* The motions. Each computes where particle i is *from* and how late it
 * leaves; the flight itself is one shared eased lerp, plus whatever offset
 * the motion adds along the way (the vortex's orbit). Coordinates may leave
 * the screen; the draw clips. */
enum {
  SPLASH_MO_RAIN,    /* fall in, column by column */
  SPLASH_MO_SCATTER, /* converge from everywhere */
  SPLASH_MO_SLIDE,   /* rows enter from alternating sides */
  SPLASH_MO_VORTEX,  /* spiral in around the centre */
  SPLASH_MO_SHUFFLE, /* the glyphs trade places, then sort themselves */
  NSPLASH_MO
};

static void splash_place(int motion, const splash_p_t *p, size_t i, size_t n,
                         const splash_p_t *all, uint32_t seed,
                         const screen_t *s, int64_t since, int asm_ms, int *ox,
                         int *oy) {
  uint32_t h = ((uint32_t)i * 2654435761u) ^ (seed * 2246822519u);
  int sx = p->tx, sy = p->ty, delay = 0;
  switch (motion) {
  case SPLASH_MO_RAIN:
    sy = -1 - (int)(h % 12);
    delay = (int)(h % 160);
    break;
  case SPLASH_MO_SCATTER:
    sx = (int)(h % (s->cols ? s->cols : 1));
    sy = (int)((h >> 9) % (s->rows ? s->rows : 1));
    delay = (int)((h >> 18) % 96);
    break;
  case SPLASH_MO_SLIDE:
    sx = (p->ty % 2) ? (int)s->cols + 2 + (int)(h % 8) : -3 - (int)(h % 8);
    delay = (p->ty * 31) % 128;
    break;
  case SPLASH_MO_SHUFFLE: {
    /* Everybody starts on somebody else's cell: a fixed rotation of the
     * particle list, which is a permutation by construction. */
    size_t j = (i + 1 + seed % (n > 1 ? n - 1 : 1)) % n;
    sx = all[j].tx;
    sy = all[j].ty;
    delay = (int)(h % 112);
    break;
  }
  case SPLASH_MO_VORTEX:
  default: delay = (int)(h % 64); break;
  }

  int e = splash_ease(splash_p8(since, asm_ms, delay));
  *ox = sx + (p->tx - sx) * e / 256;
  *oy = sy + (p->ty - sy) * e / 256;

  if (motion == SPLASH_MO_VORTEX && e < 256) {
    /* An orbit that shrinks and unwinds as the flight completes. dist counts
     * a row double everywhere else, so the y radius is halved here too. */
    int r = (24 + (int)(h % 20)) * (256 - e) / 256;
    int ang = (int)(h % 360) + e * 2;
    *ox += r * expr_sin(ang + 90) / 255;
    *oy += r * expr_sin(ang) / 510;
  }
}

static color_t splash_rgb(uint32_t rgb) {
  return (color_t){.set = true,
                   .r = (uint8_t)(rgb >> 16),
                   .g = (uint8_t)(rgb >> 8),
                   .b = (uint8_t)rgb};
}

void draw_splash(app_t *a, screen_t *s) {
  if (!a->splash_until) return;
  int64_t now = now_ms_();
  if (now >= a->splash_until) {
    a->splash_until = 0;
    return;
  }

  size_t nlines = sizeof LOGO / sizeof *LOGO;
  uint16_t w = 0;
  for (size_t i = 0; i < nlines; i++) {
    uint16_t c = cells(LOGO[i]);
    if (c > w) w = c;
  }
  /* Two cells of air each side, a row above and below. A screen the box does
   * not fit on gets no greeting rather than a cropped one. */
  uint16_t bw = (uint16_t)(w + 4), bh = (uint16_t)(nlines + 2);
  if (bw > s->cols || bh > s->rows) return;
  uint16_t x0 = (uint16_t)((s->cols - bw) / 2);
  uint16_t y0 = (uint16_t)((s->rows - bh) / 2);

  /* A cleared backdrop, so the logo reads over whatever a pane put there --
   * including an image, which is cleared by being cut out of its placement
   * rather than by writing cells over it. */
  app_overlay(a, (rect_t){x0, y0, bw, bh});
  /* A cleared backdrop, so the logo reads over whatever a pane put there. */
  char blank[512];
  size_t nb = bw < sizeof blank - 1 ? bw : sizeof blank - 1;
  memset(blank, ' ', nb);
  blank[nb] = 0;
  for (uint16_t y = 0; y < bh; y++)
    screen_text(s, x0, (uint16_t)(y0 + y), blank, NO_COLOR, NO_COLOR, 0);
  /* The glyphs, wherever their flight has them this frame. White, not the
   * accent: the effect passes below paint the hues, and white is the canvas
   * that takes every one of them at full saturation -- tinting an
   * already-blue glyph towards pink lands on mud. Assembly takes the first
   * two fifths of splash_ms; from then on every particle sits on its target
   * and this is exactly the static logo. */
  splash_p_t parts[SPLASH_P_MAX];
  size_t np = splash_particles(parts, x0 + 2, y0 + 1);
  int64_t since = now - (a->splash_until - CFG.splash_ms);
  int asm_ms = (int)CFG.splash_ms * 2 / 5;
  uint32_t seed = (uint32_t)a->splash_until;
  int motion = a->splash_motion >= 0 ? a->splash_motion % NSPLASH_MO
                                     : (int)((seed / NSPLASH_FX) % NSPLASH_MO);
  for (size_t i = 0; i < np; i++) {
    int px, py;
    splash_place(motion, &parts[i], i, np, parts, seed, s, since, asm_ms, &px,
                 &py);
    if (px < 0 || py < 0 || px >= s->cols || py >= s->rows) continue;
    screen_text(s, (uint16_t)px, (uint16_t)py, parts[i].glyph, CFG.default_fg,
                NO_COLOR, ATTR_BOLD);
  }

  /* The effect chain. Programs are compiled on first wear and kept for the
   * life of the process: the sources are string literals above, and a splash
   * that recompiled its expressions every frame would be spending the one
   * cost the map exists to avoid. */
  static expr_prog_t *progs[NSPLASH_FX][SPLASH_CHAIN];
  size_t idx = a->splash_fx >= 0 ? (size_t)a->splash_fx % NSPLASH_FX
                                 : (size_t)a->splash_until % NSPLASH_FX;
  const splash_fx_t *fx = &SPLASH_FX[idx];
  shader_t chain[SPLASH_CHAIN];
  size_t nc = 0;
  for (size_t i = 0; i < SPLASH_CHAIN && fx->p[i].kind; i++) {
    if (!progs[idx][i]) {
      char err[128] = {0};
      progs[idx][i] = expr_compile(fx->p[i].amount, err, sizeof err);
    }
    if (!progs[idx][i]) continue; /* cannot happen; skip the pass, not all */
    shader_make(&chain[nc], fx->p[i].kind, splash_rgb(fx->p[i].rgb), 128);
    chain[nc].channels = SHADE_FG; /* the art's pixels; see the table's note */
    chain[nc].amount_expr = progs[idx][i];
    nc++;
  }
  if (!nc) return; /* the bare logo still greets */

  shade_ctx_t ctx = {
      .now_ms = now,
      .state_ms = since, /* the splash's own age, for one-shot effects */
      .default_fg = CFG.default_fg,
      .default_bg = CFG.default_bg,
  };
  note_animation(a, chain, nc);
  shade_apply(s, chain, nc, (rect_t){x0, y0, bw, bh}, NULL, &ctx);
}
