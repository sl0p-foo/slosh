/* Layout, tree edits, resizing, equalising, rotating, focus. Split from app.c. */
#define _GNU_SOURCE
#include "app.h"

#include <ghostty/vt.h>
#include <ctype.h>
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
#include "openpath.h"
#include "app_internal.h"

/* ---- layout: a pure function of the tree and the rect ------------------- */

/* The space between two siblings, which every piece of gap arithmetic — the
 * layout, the fit check, the resize clamp — must agree on. Compact packs
 * panes against 1-cell divider lines, so the "gap" is exactly the divider,
 * whichever axis: `gap` and `gap_aspect` are about air, and compact has
 * none. */
uint16_t eff_gap(split_dir_t dir) {
  if (CFG.compact) return 1;
  return dir == SPLIT_COLS ? (uint16_t)(CFG.gap * CFG.gap_aspect) : CFG.gap;
}

/* Every leaf under a node, in tree order. */
size_t collect_leaves(node_t *n, node_t **out, size_t cap, size_t k) {
  if (!n || k >= cap) return k;
  if (n->kind == NODE_LEAF) {
    out[k++] = n;
    return k;
  }
  for (size_t i = 0; i < n->nkids; i++)
    k = collect_leaves(n->kids[i], out, cap, k);
  return k;
}

/* Does anything under here still want space in the layout? A floating pane
 * does not: it is placed over the layout, not by it. */
static bool subtree_live(node_t *n) {
  if (!n) return false;
  if (n->kind == NODE_LEAF) return !n->minimized && !n->floating;
  for (size_t i = 0; i < n->nkids; i++)
    if (subtree_live(n->kids[i])) return true;
  return false;
}

size_t collect_minimized(node_t *n, node_t **out, size_t cap, size_t k) {
  if (!n || k >= cap) return k;
  if (n->kind == NODE_LEAF) {
    if (n->minimized) out[k++] = n;
    return k;
  }
  for (size_t i = 0; i < n->nkids; i++)
    k = collect_minimized(n->kids[i], out, cap, k);
  return k;
}

/* The floats, in tree order; the draw pass sorts them by raise stamp. A
 * minimised float is in the strip, not on screen, so it is not collected. */
size_t collect_floating(node_t *n, node_t **out, size_t cap, size_t k) {
  if (!n || k >= cap) return k;
  if (n->kind == NODE_LEAF) {
    if (n->floating && !n->minimized) out[k++] = n;
    return k;
  }
  for (size_t i = 0; i < n->nkids; i++)
    k = collect_floating(n->kids[i], out, cap, k);
  return k;
}

size_t count_leaves(node_t *n) {
  if (!n) return 0;
  if (n->kind == NODE_LEAF) return 1;
  size_t k = 0;
  for (size_t i = 0; i < n->nkids; i++) k += count_leaves(n->kids[i]);
  return k;
}

/* A collapsed pane keeps running and keeps its size — it is simply not drawn,
 * and deliberately not resized, so nothing inside it reflows to one row and
 * back while you drag a terminal narrower. */
static void collapse_leaf(node_t *leaf, rect_t r) {
  leaf->collapsed = true;
  leaf->hidden = true;
  leaf->rect = r;
  /* `content` is deliberately left alone. It is the size the program inside
   * still believes it has — it was not resized on the way in and must not
   * appear to have been — and nothing draws a collapsed pane's content, so a
   * header rect there would only be a more convincing lie. */
}

/* The splits above a flattened stack span the whole area and draw nothing.
 * Their children no longer sit side by side, so the gap loop in draw_node
 * finds no gap between any two of them and registers no resize handles —
 * which is right, because there is nothing left to resize. */
static void span_splits(node_t *n, rect_t r) {
  if (!n || n->kind == NODE_LEAF) return;
  n->rect = r;
  n->collapsed = false;
  for (size_t i = 0; i < n->nkids; i++) span_splits(n->kids[i], r);
}

node_t *first_leaf_of(node_t *n) {
  while (n && n->kind == NODE_SPLIT) n = n->kids[0];
  return n;
}

/* Laying out happens twice: once to ask whether the tab fits at all, and once
 * to do it. The probe must not resize any pane, because a pane it lays out
 * normally may be a header by the time the real pass is done, and a pane that
 * is about to be collapsed must not be told a size it will never show. */
typedef struct {
  node_t *focus;
  bool apply;    /* false during the probe */
  bool overflow; /* some node could not give its children their floor */
  /* Lay out leaves the tree normally skips. The flatten paths set it because
   * down there every pane is a row and being minimised or floating is not a
   * different thing to be; the float placement sets it because placing a
   * float *is* laying out a leaf the tree skipped. */
  bool place_hidden;
} layout_ctx_t;

static void layout_node(node_t *n, rect_t r, layout_ctx_t *ctx);

/* The collapse: the hierarchy stops existing for as long as it does not fit.
 *
 * Every pane under this node becomes one row in a flat list, with the focused
 * one opened below them. Nesting is exactly what there is no room to express,
 * so a subtree that cannot fit does not get to keep spending rows saying how
 * its panes are arranged — and a reader in this state wants "which pane",
 * not "which arrangement".
 *
 * Flat also makes every pane reachable. Collapsing a *subtree* to one header
 * gave every leaf inside it the same rect and one hit for the first of them,
 * so the rest could not be clicked at all. One row each fixes that by
 * construction.
 *
 * Headers first and the body below, rather than the open pane sitting in its
 * own position: switching then moves only the content, and the list you are
 * picking from holds still. The tree order it would have preserved is the
 * thing being flattened away anyway.
 *
 * Recomputed from the rect every frame, so there is no state to go stale —
 * which is the whole argument for D6 over swap layouts. */
static void layout_stack(node_t *n, rect_t r, layout_ctx_t *ctx) {
  node_t *leaves[64];
  size_t nl = collect_leaves(n, leaves, 64, 0);
  if (!nl) return;
  ctx->place_hidden = true; /* a list holds every pane, floats included */

  size_t expanded = 0;
  for (size_t i = 0; i < nl; i++)
    if (ctx->focus && leaves[i] == ctx->focus) expanded = i;

  span_splits(n, r);

  uint16_t headers = (uint16_t)(nl - 1);
  uint16_t body = r.h > headers ? (uint16_t)(r.h - headers) : 1;

  uint16_t y = r.y;
  for (size_t i = 0; i < nl; i++) {
    if (i == expanded) continue;
    collapse_leaf(leaves[i], (rect_t){r.x, y, r.w, 1});
    y = (uint16_t)(y + 1);
  }
  layout_node(leaves[expanded], (rect_t){r.x, y, r.w, body}, ctx);
}

/* Not even room for one row per pane plus something to look at: show the
 * focused pane and nothing else. The alternative is rects that do not fit on
 * the screen, and a pane one cell tall helps no one. */
static void layout_solo(node_t *n, rect_t r, layout_ctx_t *ctx) {
  node_t *leaves[64];
  size_t nl = collect_leaves(n, leaves, 64, 0);
  if (!nl) return;
  ctx->place_hidden = true; /* the shown pane may be a float (zoomed, say) */

  size_t expanded = 0;
  for (size_t i = 0; i < nl; i++)
    if (ctx->focus && leaves[i] == ctx->focus) expanded = i;

  span_splits(n, r);
  for (size_t i = 0; i < nl; i++)
    if (i != expanded) collapse_leaf(leaves[i], (rect_t){r.x, r.y, 0, 0});
  layout_node(leaves[expanded], r, ctx);
}

static void layout_node(node_t *n, rect_t r, layout_ctx_t *ctx) {
  /* Minimised panes are placed by the strip and floating ones by the float
   * pass, not by the tree. Returning before touching the rect leaves that
   * placement standing, and returning before the floor check is right too: a
   * pane that is one row by request is not a pane that failed to fit. */
  if (n->kind == NODE_LEAF && (n->minimized || n->floating) &&
      !ctx->place_hidden)
    return;

  n->rect = r;
  n->collapsed = false;
  if (n->kind == NODE_LEAF) n->hidden = false;
  if (n->kind == NODE_LEAF) {
    /* content is the frame deflated by its border and its padding, per side; a
     * rect too small for a frame gets neither, and the pane takes the whole
     * thing. Horizontal padding is aspect-corrected, like the gap: the config's
     * numbers are rows, so a square-looking ring is one number rather than an
     * arithmetic problem.
     *
     * A compact tiled pane spends no border cells at all: the lines live
     * outside its rect, between the rects, so content is the rect minus
     * padding only. Floats keep the classic frame — they are overlays, and an
     * overlay needs its own edge — and so does everything laid out through
     * the flatten/zoom paths (`place_hidden`), where the pane on show is not
     * packed against anything. */
    bool classic = !CFG.compact || n->floating || ctx->place_hidden;
    bool framed = classic && r.w >= 3 && r.h >= 3;
    uint16_t bord = framed ? 1 : 0;
    bool pads = framed || !classic;
    uint16_t left =
        (uint16_t)(bord + (pads ? CFG.pad_left * CFG.gap_aspect : 0));
    uint16_t right =
        (uint16_t)(bord + (pads ? CFG.pad_right * CFG.gap_aspect : 0));
    uint16_t top = (uint16_t)(bord + (pads ? CFG.pad_top : 0));
    uint16_t bottom = (uint16_t)(bord + (pads ? CFG.pad_bottom : 0));
    n->content = (rect_t){
        .x = (uint16_t)(r.x + left),
        .y = (uint16_t)(r.y + top),
        .w = (uint16_t)(r.w > left + right ? r.w - left - right : 1),
        .h = (uint16_t)(r.h > top + bottom ? r.h - top - bottom : 1),
    };
    if (ctx->apply && !n->hidden)
      pane_resize(n->pane, n->content.w, n->content.h);

    /* A pane has to clear the floor in *both* directions, whatever arrangement
     * produced it. The check on a split node only ever asks about the
     * dimension that node divides — a row split asks about height and never
     * about width — so a column of stacked panes could be squeezed to four
     * cells wide with nothing in the tree responsible for noticing. The leaf
     * is the only place that can see both of its own sides. */
    if (r.w < MIN_PANE_COLS || r.h < MIN_PANE_ROWS) ctx->overflow = true;
    return;
  }

  /* Divide among the children that still want space. A split with one live
   * child is that child, exactly as a split with one child would be. */
  node_t *live[64];
  size_t k = 0;
  for (size_t i = 0; i < n->nkids && k < 64; i++)
    if (subtree_live(n->kids[i])) live[k++] = n->kids[i];
  if (k == 0) return;
  if (k == 1) {
    layout_node(live[0], r, ctx);
    return;
  }

  uint16_t gap = eff_gap(n->dir);
  uint16_t total = n->dir == SPLIT_COLS ? r.w : r.h;

  /* Does every child clear the floor? If not, this node collapses — a local
   * decision, made from this rect, affecting nothing above or below it. */
  uint16_t floor_ = n->dir == SPLIT_COLS ? MIN_PANE_COLS : MIN_PANE_ROWS;
  uint16_t need = (uint16_t)(k * floor_ + gap * (k - 1));
  if (total < need) {
    /* Report and stop. Whether this becomes a stack is not this node's call
     * any more: a tab is either laid out or it is a list, and half a screen of
     * each is the state nobody wants to be looking at. layout() decides, once,
     * for the whole tab. */
    ctx->overflow = true;
    return;
  }

  uint16_t gaps = (uint16_t)(gap * (k - 1));
  uint16_t avail = total > gaps ? (uint16_t)(total - gaps) : (uint16_t)k;
  if (avail / k == 0) { /* below one cell each, nothing sensible is left */
    ctx->overflow = true;
    return;
  }

  /* Sizes are proportional to weights; the remainder goes to the widest
   * children, largest first, so nothing drifts and nothing rounds to zero. */
  long total_weight = 0;
  for (size_t i = 0; i < k; i++) total_weight += live[i]->weight;
  if (total_weight <= 0) total_weight = 1;

  uint16_t sizes[64];
  uint16_t used = 0;
  for (size_t i = 0; i < k && i < 64; i++) {
    long want = (long)avail * live[i]->weight / total_weight;
    if (want < 1) want = 1;
    sizes[i] = (uint16_t)want;
    used = (uint16_t)(used + sizes[i]);
  }
  for (size_t i = 0; used < avail && i < k; i = (i + 1) % k) {
    sizes[i]++;
    used++;
  }
  for (size_t i = 0; used > avail && i < k; i = (i + 1) % k) {
    if (sizes[i] > 1) {
      sizes[i]--;
      used--;
    }
  }

  uint16_t pos = n->dir == SPLIT_COLS ? r.x : r.y;
  for (size_t i = 0; i < k; i++) {
    uint16_t size = sizes[i];
    rect_t cr = n->dir == SPLIT_COLS
                    ? (rect_t){.x = pos, .y = r.y, .w = size, .h = r.h}
                    : (rect_t){.x = r.x, .y = pos, .w = r.w, .h = size};
    layout_node(live[i], cr, ctx);
    pos = (uint16_t)(pos + size + gap);
  }
}

#define STRIP_ROWS (CFG.status_bar ? 1 : 0)
#define LINE_ROWS (CFG.status_line ? 1 : 0)

/* The narrowest a sidebar is worth having, and the narrowest this code will
 * shrink one to on its own. A config that asks for less than TAB_BAR_MIN is
 * taken at its word -- someone who wrote `tab_bar_width 8` wants the sliver
 * -- but a width nobody asked for is never invented below TAB_BAR_FIT, where
 * " 12:name " stops fitting and the list is numbers and ellipses. */
#define TAB_BAR_MIN 8
#define TAB_BAR_FIT 14
#define TAB_BAR_MAX 60

/* The sidebar's width this frame: what the config asked for, held to a range
 * where it is neither an unreadable sliver nor half the screen, and then to
 * the room this terminal actually has. Clamped at use rather than at parse,
 * so a config written for a big terminal degrades on a small one instead of
 * erroring -- and it degrades by narrowing first, because a sidebar three
 * columns thinner is still the list you navigate by, while one that jumps to
 * the top row moves every target you were aiming at.
 *
 * Two ceilings, both about the panes rather than about the bar: the columns
 * left after the width a pane collapses at (plus the gap either side), and a
 * third of the screen, whatever that arithmetic says. The second is the one
 * that does the work on a small terminal -- 18 columns is a margin next to a
 * 100-column screen and a sidecar next to a 50-column one, and the bar is
 * chrome for the panes either way.
 *
 * Zero when what is left is narrower than the bar is worth: the caller reads
 * that as "no room for a sidebar at all" and puts the strip back on top. */
/* tab_bar_slim's width: not a number anybody configures but the sum of what a
 * row of it holds -- the frame's own columns, the padding, the widest index
 * and the bell's mark with the space before it -- so a narrower mark or less
 * padding is a narrower bar without a second knob to keep in step. The bell
 * is reserved whether or not anything has rung: a bar that widened when a
 * pane rang would reflow every pane beside it, which is a bell nobody wants.
 * The `+` row is the one thing wider than a tab can be (a long newtab_mark),
 * and it is room the button gets rather than a mark painted over a pane. */
static uint16_t tab_bar_slim_cols(const app_t *a) {
  uint16_t digits = 1;
  for (size_t n = a ? a->ntabs : 1; n >= 10; n /= 10) digits++;
  uint16_t row = digits;
  if (CFG.bell_indicator && CFG.bell_mark[0])
    row = (uint16_t)(row + 1 + cells(CFG.bell_mark));
  if (CFG.newtab_button && CFG.newtab_mark[0]) {
    uint16_t btn = (uint16_t)(cells(CFG.newtab_mark) + 1);
    if (btn > row + CFG.tab_pad_right)
      row = (uint16_t)(btn - CFG.tab_pad_right);
  }
  uint16_t w = (uint16_t)(row + CFG.tab_pad_left + CFG.tab_pad_right);
  if (CFG.tab_bar_chrome) w = (uint16_t)(w + (CFG.compact ? 1 : 2));
  return w;
}

uint16_t app_tab_bar_cols(const app_t *a) {
  if (CFG.tab_bar_slim) {
    /* Already as narrow as it can be, so there is nothing to shrink to: it
     * fits, or it goes on top. Same two rules as the wide bar otherwise --
     * the configured cutoff if there is one, else the panes' floor. */
    uint16_t w = tab_bar_slim_cols(a);
    if (!a) return w;
    if (CFG.tab_bar_collapse)
      return (unsigned)a->cols >= (unsigned)w + CFG.tab_bar_collapse ? w : 0;
    return (unsigned)a->cols >= (unsigned)w + CFG.min_pane_cols + 4 ? w : 0;
  }
  uint16_t w = CFG.tab_bar_width;
  if (w < TAB_BAR_MIN) w = TAB_BAR_MIN;
  if (w > TAB_BAR_MAX) w = TAB_BAR_MAX;
  if (!a) return w;

  /* tab_bar_collapse: the cutoff, said outright. No narrowing and no third
   * of the screen -- the sidebar is the width you asked for until fewer
   * than N columns would be left beside it, then it is the top row. One
   * number you can predict beats an arithmetic you have to reproduce. */
  if (CFG.tab_bar_collapse)
    return (unsigned)a->cols >= (unsigned)w + CFG.tab_bar_collapse ? w : 0;

  uint16_t spare = a->cols > (uint16_t)(CFG.min_pane_cols + 4)
                       ? (uint16_t)(a->cols - CFG.min_pane_cols - 4)
                       : 0;
  uint16_t third = (uint16_t)(a->cols / 3);
  if (spare > third) spare = third;

  /* The floor to shrink against: never wider than what was configured, so a
   * deliberately narrow bar is not "grown" into a fallback it never asked
   * for, and never narrower than a legible one. */
  uint16_t least = w < TAB_BAR_FIT ? w : TAB_BAR_FIT;
  if (spare < least) return 0;
  return w < spare ? w : spare;
}

/* The rows a sidebar needs before it starts hiding doors: its own top air,
 * the frame's two lines, a row per tab, the `+`, and the status line's row
 * underneath. Everything else in there -- the gaps, the pads, the statuses --
 * already gives itself up a row at a time when the list is short of room, so
 * it is the labels and the button that set the floor. */
static uint16_t tab_bar_min_rows(const app_t *a) {
  uint16_t need = (uint16_t)(CFG.compact ? 0 : CFG.gap);
  if (CFG.tab_bar_chrome) need = (uint16_t)(need + 2);
  if (CFG.newtab_button && CFG.newtab_mark[0]) need++;
  if (CFG.status_line) need++;
  return (uint16_t)(need + a->ntabs);
}

/* The side the strip actually lands on this frame. The configured side,
 * except on a terminal too small to seat it, where it falls back to the top
 * row: a sidebar that leaves no room for the panes -- or no room for its own
 * list -- is chrome displacing the thing it is chrome for. Re-derived per
 * frame like the layout itself, so a resize moves the bar without anyone
 * storing state.
 *
 * Too narrow is app_tab_bar_cols' answer, after it has tried shrinking. Too
 * short is this function's: the sidebar spends a row per tab, so a wide but
 * short terminal runs out of list before it runs out of screen, and the tabs
 * that fall off the bottom are not clipped but unreachable. The strip lays
 * the same tabs along one row -- but only while that row can hold them, so
 * the fallback is conditional on the strip actually being the better seat.
 * Eight columns is about what a tab cell costs at its most squeezed; if the
 * tabs would not fit there either, nothing is gained by moving them and the
 * configured side stands. */
int app_tab_bar_side(const app_t *a) {
  int side = CFG.tab_bar_side;
  if (side == TAB_BAR_TOP || !CFG.status_bar) return TAB_BAR_TOP;
  if (!app_tab_bar_cols(a)) return TAB_BAR_TOP;
  if (a->rows < tab_bar_min_rows(a) && a->ntabs * 8 <= a->cols)
    return TAB_BAR_TOP;
  return side;
}

node_t *pane_by_id(app_t *a, uint32_t id); /* defined below */
size_t tab_of(app_t *a, node_t *n);

/* Clamp a wanted rect into the tab's area. Derived every frame from the
 * intent and the area, never written back: a float squeezed by a small
 * terminal is exactly where you put it when the room comes back — the same
 * property the weights promise across a collapse/expand cycle. */
static rect_t float_clamp(rect_t want, rect_t area) {
  rect_t r = want;
  if (!r.w || !r.h) { /* never placed: centred, two thirds of the area */
    r.w = (uint16_t)(area.w * 2 / 3);
    r.h = (uint16_t)(area.h * 2 / 3);
    r.x = (uint16_t)(area.x + (area.w - r.w) / 2);
    r.y = (uint16_t)(area.y + (area.h - r.h) / 2);
  }
  /* The same floor the tree holds a leaf's whole rect to. */
  if (r.w < MIN_PANE_COLS) r.w = MIN_PANE_COLS;
  if (r.h < MIN_PANE_ROWS) r.h = MIN_PANE_ROWS;
  if (r.w > area.w) r.w = area.w;
  if (r.h > area.h) r.h = area.h;
  /* An axis that was sized but never positioned: centred now, centred again
   * next frame at whatever size the terminal is by then, until an explicit
   * move or resize writes a real coordinate over the sentinel. */
  if (r.x == FLOAT_CENTRE) r.x = (uint16_t)(area.x + (area.w - r.w) / 2);
  if (r.y == FLOAT_CENTRE) r.y = (uint16_t)(area.y + (area.h - r.h) / 2);
  if (r.x < area.x) r.x = area.x;
  if (r.y < area.y) r.y = area.y;
  if (r.x + r.w > area.x + area.w) r.x = (uint16_t)(area.x + area.w - r.w);
  if (r.y + r.h > area.y + area.h) r.y = (uint16_t)(area.y + area.h - r.h);
  return r;
}

/* Give every float its rect for this frame. Reuses the leaf branch of
 * layout_node — frame, padding, content, resize — rather than a second copy
 * of that arithmetic, with a ctx of its own so a float below the floor
 * cannot flatten the tab: the clamp is the answer down here, not the list. */
static void place_floats(app_t *a, rect_t area) {
  node_t *fl[64];
  size_t nf = collect_floating(cur(a)->root, fl, 64, 0);
  layout_ctx_t ctx = {
      .focus = cur(a)->focus, .apply = true, .place_hidden = true};
  for (size_t i = 0; i < nf; i++)
    layout_node(fl[i], float_clamp(fl[i]->float_rect, area), &ctx);
}

/* No live tiled pane under this root? The float guard refuses to *make* that
 * state, but closing the last tiled pane, or moving it to another tab, can
 * still reach it — and a tab that is only overlays is overlays over nothing.
 * So the top float lands. Same shape as the minimised-focus rule below:
 * checked once, here, rather than at each place the tree can lose a leaf. */
static void ensure_tiled(app_t *a) {
  node_t *leaves[64];
  size_t nl = collect_leaves(cur(a)->root, leaves, 64, 0);
  node_t *top = NULL;
  for (size_t i = 0; i < nl; i++) {
    if (!leaves[i]->minimized && !leaves[i]->floating) return; /* all is well */
    if (leaves[i]->floating && !leaves[i]->minimized &&
        (!top || leaves[i]->raised > top->raised))
      top = leaves[i];
  }
  if (top) top->floating = false;
}

/* The rect a tab lays out into: the screen minus the strip, the status line
 * and the outer gap. Factored so the float edits can ask the same question
 * the layout answers, rather than a second copy of this arithmetic. */
static rect_t tab_area(app_t *a) {
  /* Compact reserves exactly the outer frame: one cell a side, drawn as one
   * ring around the whole tab rather than a border per pane. The ring is
   * also where the top row of panes put their titles, so it is not optional
   * air the way the gap is. */
  uint16_t gx, gy;
  if (CFG.compact) {
    gx = a->cols >= 3 ? 1 : 0;
    gy = a->rows >= 3 ? 1 : 0;
  } else {
    gx = (uint16_t)(CFG.gap * CFG.gap_aspect);
    gy = CFG.gap;
  }
  /* A sidebar spends columns on one edge instead of the top row; the strip's
   * row comes back to the panes. The status line below is untouched either
   * way -- it keeps the full width (LINE_ROWS is subtracted from the height
   * alone, never from the sidebar's rows: the sidebar stops above it). */
  int side = app_tab_bar_side(a);
  uint16_t sw = side != TAB_BAR_TOP ? app_tab_bar_cols(a) : 0;
  uint16_t strip = side == TAB_BAR_TOP ? STRIP_ROWS : 0;
  uint16_t top = (uint16_t)(gy + strip);
  uint16_t lx = (uint16_t)(gx + (side == TAB_BAR_LEFT ? sw : 0));
  uint16_t wsub = (uint16_t)(2 * gx + sw);
  return (rect_t){.x = lx,
                  .y = top,
                  .w = (uint16_t)(a->cols > wsub ? a->cols - wsub : a->cols),
                  .h = (uint16_t)(a->rows > top + gy + LINE_ROWS
                                      ? a->rows - top - gy - LINE_ROWS
                                      : 1)};
}

/* The same rect for the draw passes: the compact frame ring and the outer
 * split affordances are drawn against it, and recomputing it there would be a
 * second opinion about where the layout put everything. */
rect_t app_tab_area(app_t *a) { return tab_area(a); }

/* A grid whose cells have equal shares of both axes, independent of the
 * split weights in each tab. Cap the visible rows/columns rather than making
 * every pane illegibly small when many tabs are open. */
size_t gallery_columns(app_t *a) {
  rect_t r = tab_area(a);
  size_t cols = 1, max = r.w / 18;
  if (!max) max = 1;
  while (cols < a->ntabs && cols < max &&
         (cols + 1) * (cols + 1) * 2 * (size_t)r.h <= a->ntabs * (size_t)r.w)
    cols++;
  return cols;
}

size_t gallery_capacity(app_t *a) {
  rect_t r = tab_area(a);
  size_t rows = r.h / 6;
  if (!rows) rows = 1;
  return gallery_columns(a) * rows;
}

rect_t gallery_rect(app_t *a, size_t slot) {
  rect_t r = tab_area(a);
  size_t cols = gallery_columns(a), cap = gallery_capacity(a);
  size_t rows = (a->ntabs < cap ? a->ntabs : cap) / cols;
  if ((a->ntabs < cap ? a->ntabs : cap) % cols) rows++;
  if (!rows) rows = 1;
  size_t col = slot % cols, row = slot / cols;
  uint16_t x0 = (uint16_t)(r.x + col * r.w / cols);
  uint16_t x1 = (uint16_t)(r.x + (col + 1) * r.w / cols);
  uint16_t y0 = (uint16_t)(r.y + row * r.h / rows);
  uint16_t y1 = (uint16_t)(r.y + (row + 1) * r.h / rows);
  return (rect_t){x0, y0, (uint16_t)(x1 - x0), (uint16_t)(y1 - y0)};
}

bool app_toggle_gallery(app_t *a) {
  if (!a->ntabs) return false;
  if (a->gallery) {
    a->gallery = false;
    /* All gallery panes were temporarily resized, including those in tabs
     * nobody visited. Restore their real pty sizes before the next frame. */
    for (size_t i = 0; i < a->ntabs; i++) layout_tab(a, i);
  } else {
    a->gallery = true;
    a->gallery_tab = cur(a)->id;
    a->prefix = false;
  }
  return a->gallery;
}

/* Lay out a tab that is not the one on screen.
 *
 * `layout` is written around `cur(a)` -- zoom, focus, the minimised strip and
 * the floats are all that tab's -- so this borrows the cursor for the length
 * of one pass rather than growing a second copy of the arithmetic. Nothing
 * observes `a->cur` in between: no compose, no input, no frame.
 *
 * It exists because a pane's size comes from a layout pass, and a tab nobody
 * has looked at never had one: a pane built or moved into a background tab
 * stayed 1x1, and a program in it drew into a single cell. That was invisible
 * for as long as making a pane elsewhere *also* jumped the view to it -- the
 * jump is what sized it. Panes can now be made without that jump, so the
 * sizing has to be asked for on purpose. */
void layout_tab(app_t *a, size_t ti) {
  if (!a->ntabs || ti >= a->ntabs) return;
  if (ti == a->cur) {
    layout(a);
    return;
  }
  size_t save = a->cur;
  a->cur = ti;
  layout(a);
  a->cur = save;
  layout(a); /* leave the viewed tab's geometry as it was found */
}

void layout(app_t *a) {
  if (!a->ntabs) return;
  /* Re-derived below, like everything else about a layout pass: whether this
   * tab is a layout or a list (D6). Recorded because a tree edit needs to be
   * able to ask what its edit did — a turn that flattens the tab is a turn
   * nobody asked for. */
  a->flattened = false;
  rect_t r = tab_area(a);
  node_t *root = cur(a)->root;
  if (!root) return;

  ensure_tiled(a);

  /* Focusing a minimised pane is how you get it back, and it is checked here
   * rather than in the several places focus can move: any route that ends with
   * this pane focused restores it, including ones that do not exist yet. */
  if (cur(a)->focus && cur(a)->focus->minimized)
    cur(a)->focus->minimized = false;

  /* Focusing a float raises it. Stamped here for the same reason the rule
   * above lives here: every route to "this float is focused" raises it, and
   * the guard keeps the counter still while it is already on top. */
  if (cur(a)->focus && cur(a)->focus->floating &&
      cur(a)->focus->raised != a->raise_seq)
    cur(a)->focus->raised = ++a->raise_seq;

  /* A zoomed pane is the whole tab. Reuses the solo path rather than adding a
   * third arrangement: "show this one and nothing else" is a thing the layout
   * already knew how to do, it just used to be a last resort rather than a
   * request. The id is validated here so a zoom cannot outlive its pane. */
  if (cur(a)->zoom) {
    node_t *z = pane_by_id(a, cur(a)->zoom);
    if (!z || tab_of(a, z) != a->cur) {
      cur(a)->zoom = 0;
    } else {
      layout_ctx_t only = {.focus = z, .apply = true};
      layout_solo(root, r, &only);
      return;
    }
  }

  /* Ask first, then do it. A tab is either laid out or it is a list of panes;
   * there is no third state where one half of the screen is a stack and the
   * other half is not, because that is the arrangement that explains neither
   * what happened nor what to do about it.
   *
   * So the question is asked of the whole tab: if *any* node cannot give its
   * children their floor, the entire tab flattens. The probe is the real
   * layout with resizing switched off, rather than a second implementation of
   * the same arithmetic — two copies of "does this fit" is exactly how the
   * guide and the layout would start disagreeing. */
  /* Minimised panes come out of the layout and sit in a strip along the
   * bottom: one bar, however many there are — a row each would let putting
   * things away cost more room than having them out, which is the opposite
   * of the point. The bar is three rows, because each entry is drawn as a
   * miniature pane frame (draw_min_bar): a frame is what a pane looks like
   * in this program, so a put-away pane wearing one reads as a pane you can
   * click rather than as a caption — which a row of dim names turned out to
   * be mistaken for. Fixed cost while anything is minimised, zero when
   * nothing is. */
  node_t *mins[64];
  size_t nmin = collect_minimized(root, mins, 64, 0);
  rect_t tree_r = r;
  bool no_room = false;
  cur(a)->min_bar = (rect_t){0, 0, 0, 0};
  if (nmin) {
    /* Compact spends one row more: a compact pane's bottom border is the
     * shared line one cell *outside* its rect, and with the bar directly
     * below, that cell is the chips' top row -- the chips sat on the border.
     * The extra row gives the line somewhere to live; draw_compact_lines
     * strokes it. A classic pane carries its own bottom border and needs no
     * such row. */
    uint16_t bar_rows = CFG.compact ? 4 : 3;
    if (r.h >= (uint16_t)(MIN_PANE_ROWS + 2 + bar_rows)) {
      tree_r.h = (uint16_t)(r.h - bar_rows);
      cur(a)->min_bar = (rect_t){r.x, (uint16_t)(r.y + r.h - 3), r.w, 3};
    } else {
      no_room = true;
    }
  }

  layout_ctx_t probe = {.focus = cur(a)->focus, .apply = false};
  layout_node(root, tree_r, &probe);
  /* Nowhere to put the bar means nowhere to put anything: flatten, where every
   * pane is a row and being minimised is not a different thing to be. */
  if (no_room) probe.overflow = true;

  layout_ctx_t real = {.focus = cur(a)->focus, .apply = true};
  if (!probe.overflow) {
    layout_node(root, tree_r, &real);
    /* They are drawn by the bar, not as panes: no rect of their own. */
    for (size_t i = 0; i < nmin; i++)
      collapse_leaf(mins[i], (rect_t){r.x, r.y, 0, 0});
    /* Floats go over the whole tab area, min bar included: the bar owns no
     * global verbs, and a float can be moved off it. */
    place_floats(a, r);
    return;
  }
  a->flattened = true;
  cur(a)->min_bar = (rect_t){0, 0, 0, 0}; /* a list has no separate bar */
  if (r.h >= (uint16_t)(count_leaves(root) + 2)) {
    /* One row per pane, plus a body worth opening into: a frame is two rows. */
    layout_stack(root, r, &real);
  } else {
    layout_solo(root, r, &real);
  }
}

void app_write_focused(app_t *a, const void *buf, size_t len) {
  if (cur(a)->focus) pane_write(cur(a)->focus->pane, buf, len);
}

/* The same, into a pane named by id -- the one a caller can use without first
 * stealing focus from whoever has it. `id` 0 means the focused pane, as
 * everywhere. False when there is no such pane, so a script that names one
 * that has gone hears about it instead of writing into a stranger's shell. */
bool app_write_pane(app_t *a, uint32_t id, const void *buf, size_t len) {
  if (!id) {
    if (!cur(a)->focus) return false;
    pane_write(cur(a)->focus->pane, buf, len);
    return true;
  }
  node_t *n = pane_by_id(a, id);
  if (!n || n->kind != NODE_LEAF) return false;
  pane_write(n->pane, buf, len);
  return true;
}

/* One pane's viewport as text, by id (0 = focused). NULL when there is no such
 * pane or nothing to read; caller frees. Reads the pane's own terminal, so a
 * pane in a tab nobody is looking at answers exactly as one on screen does. */
char *app_pane_text(app_t *a, uint32_t id) {
  node_t *n = id ? pane_by_id(a, id) : cur(a)->focus;
  if (!n || n->kind != NODE_LEAF) return NULL;
  return pane_viewport_text(n->pane);
}

void app_resize(app_t *a, uint16_t cols, uint16_t rows) {
  a->cols = cols;
  a->rows = rows;
  layout(a);
}

static void set_cell_px_cb(node_t *n, void *ud) {
  const uint16_t *px = ud;
  pane_set_cell_px(n->pane, px[0], px[1]);
}

void app_set_cell_px(app_t *a, uint16_t w, uint16_t h) {
  if (!w || !h || (w == a->cell_w && h == a->cell_h)) return;
  a->cell_w = w;
  a->cell_h = h;
  uint16_t px[2] = {w, h};
  /* Every pane, not just the visible ones: a background tab's program may be
   * drawing images too, and it should not have to be looked at to find out
   * how big a cell is. */
  walk_all(a, set_cell_px_cb, px);
}

void app_cell_px(const app_t *a, uint16_t *w, uint16_t *h) {
  if (w) *w = a->cell_w;
  if (h) *h = a->cell_h;
}

/* ---- tree edits --------------------------------------------------------- */

static void replace_child(node_t *parent, node_t *old, node_t *new_) {
  for (size_t i = 0; i < parent->nkids; i++)
    if (parent->kids[i] == old) {
      parent->kids[i] = new_;
      new_->parent = parent;
      return;
    }
}

/* The pane a split makes. NULL argv means "whatever this session runs", which
 * is the ordinary case; a command makes it a task pane instead. */
static node_t *split_node_with(app_t *a, node_t *leaf, split_dir_t dir,
                               bool before, const char *const *argv,
                               const char *label);

void split_node(app_t *a, node_t *leaf, split_dir_t dir, bool before) {
  split_node_with(a, leaf, dir, before, NULL, NULL);
}

/* Put `node` beside `leaf`, splitting `dir`, on the side `before` names.
 *
 * The tree surgery of a split without the pane: `split_node_with` hands it a leaf
 * it just made, and moving a pane between tabs hands it one that already exists
 * somewhere else. `t` is the tab `leaf` lives in, because replacing a root has to
 * land on the right one -- `cur(a)` was right only while the only caller was
 * splitting the pane you were looking at. */
static void place_beside(app_t *a, tab_t *t, node_t *leaf, node_t *node,
                         split_dir_t dir, bool before) {
  /* A zoomed tab shows one pane and nothing else, so a pane arriving in it
   * would be hidden behind the pane filling it — which looks exactly like the
   * split, the move or the editor having failed. Whoever asked for a new pane
   * asked to see it, so the zoom yields. Here rather than in each caller,
   * because every way a pane lands beside another funnels through this. */
  t->zoom = 0;
  /* Growing an existing split in the same direction keeps the tree flat, so
   * three vertical splits are three equal columns rather than 1/2 + 1/4 + 1/4. */
  if (leaf->parent && leaf->parent->dir == dir) {
    node_t *p = leaf->parent;
    p->kids = realloc(p->kids, (p->nkids + 1) * sizeof *p->kids);
    size_t at = 0;
    while (at < p->nkids && p->kids[at] != leaf) at++;
    size_t slot = before ? at : at + 1;
    memmove(&p->kids[slot + 1], &p->kids[slot],
            (p->nkids - slot) * sizeof *p->kids);
    p->kids[slot] = node;
    node->parent = p;
    p->nkids++;
  } else {
    node_t *sp = calloc(1, sizeof *sp);
    sp->kind = NODE_SPLIT;
    sp->id = ++a->next_id;
    sp->weight = leaf->weight; /* the new split inherits the pane's share */
    leaf->weight = WEIGHT_UNIT;
    node->weight = WEIGHT_UNIT;
    sp->dir = dir;
    sp->nkids = 2;
    sp->kids = malloc(2 * sizeof *sp->kids);
    sp->kids[before ? 1 : 0] = leaf;
    sp->kids[before ? 0 : 1] = node;
    sp->parent = leaf->parent;
    if (leaf->parent)
      replace_child(leaf->parent, leaf, sp);
    else
      t->root = sp;
    leaf->parent = sp;
    node->parent = sp;
  }
}

static node_t *split_node_with(app_t *a, node_t *leaf, split_dir_t dir,
                               bool before, const char *const *argv,
                               const char *label) {
  if (!leaf || leaf->floating) return NULL; /* nowhere beside a float to be */
  /* A new pane opens where the pane it came out of *is*, not where the session
   * was started. Splitting inside a project and landing in whatever directory
   * the server happened to be launched from is wrong on its own, and it made a
   * saved project layout carry an absolute path to somewhere else entirely. */
  char cwdbuf[4096];
  const char *cwd = live_cwd(leaf->pane, cwdbuf, sizeof cwdbuf);
  node_t *fresh = argv ? leaf_new_ex(a, argv, cwd, false, label)
                       : leaf_new_ex(a, default_argv(a), cwd, false, "");
  if (!fresh) return NULL;

  place_beside(a, cur(a), leaf, fresh, dir, before);
  cur(a)->focus = fresh;
  layout(a);
  return fresh;
}

/* Would splitting this pane produce two panes worth having?
 *
 * This is the layout's own arithmetic, not an approximation of it: the same
 * floor, the same gap, and the same child count the split would actually
 * create — which is one more sibling when the parent already splits this way,
 * and two when it does not. Guessing here would let the guide promise a split
 * that immediately collapsed, and the guide's whole claim is that drawing and
 * the layout cannot disagree. */
bool split_fits(node_t *leaf, split_dir_t dir) {
  /* A split is a statement about the tree's arrangement, and a float is
   * precisely not arranged. False here reaches everything that offers a
   * split — the guide, the handle's click, the keyboard's floor check — so
   * a float's border never promises what the tree cannot deliver. */
  if (leaf->floating) return false;
  /* Two different questions, and the larger answer wins: min_pane is where the
   * layout gives up, min_split is where splitting stopped being worth
   * offering. A pane can clear the first and still be too small to be worth
   * halving — which is the whole point of having both. */
  uint16_t floor_ = dir == SPLIT_COLS ? CFG.min_split_cols : CFG.min_split_rows;
  uint16_t hard = dir == SPLIT_COLS ? MIN_PANE_COLS : MIN_PANE_ROWS;
  if (floor_ < hard) floor_ = hard;
  uint16_t gap = eff_gap(dir);

  size_t k;
  uint16_t total;
  if (leaf->parent && leaf->parent->dir == dir) {
    k = leaf->parent->nkids + 1;
    total = dir == SPLIT_COLS ? leaf->parent->rect.w : leaf->parent->rect.h;
  } else {
    k = 2;
    total = dir == SPLIT_COLS ? leaf->rect.w : leaf->rect.h;
  }
  if (total < (uint16_t)(k * floor_ + gap * (k - 1))) return false;

  /* And the axis this split does *not* divide has to already clear the floor,
   * because splitting will not improve it. A pane four rows tall on a short
   * terminal has room for two columns by every measure this function used to take,
   * and produces two panes the layout immediately collapses into a list -- so the
   * border was offering, and the keys were doing, something that could only undo
   * the arrangement. The same hole `layout_node` closed at the leaf: the check on a
   * split only ever asked about the dimension that split divides. */
  uint16_t across = dir == SPLIT_COLS ? leaf->rect.h : leaf->rect.w;
  uint16_t across_floor = dir == SPLIT_COLS ? MIN_PANE_ROWS : MIN_PANE_COLS;
  return across >= across_floor;
}

split_dir_t side_dir(char side) {
  return (side == 'l' || side == 'r') ? SPLIT_COLS : SPLIT_ROWS;
}

void split_focus(app_t *a, split_dir_t dir) {
  split_node(a, cur(a)->focus, dir, false);
}

/* Splitting because a person just asked for it, which is the only case the
 * floor applies to.
 *
 * The keyboard obeys the same floor the border does: a rule only the mouse
 * followed would mean the same session splits or refuses depending on how you
 * asked, and whether there is room cannot depend on that. The control API and
 * layout files go through split_focus() and are deliberately *not* bound by
 * it — a script asking for a pane is declaring what it wants, not being
 * offered something, and D6's responsive collapse is what catches it there. */
void split_focus_ui(app_t *a, split_dir_t dir) {
  node_t *n = cur(a)->focus;
  if (!n) return;
  if (n->floating) { /* its own words: the room is not the problem */
    app_toast(a, "a floating pane cannot be split");
    return;
  }
  if (!split_fits(n, dir)) {
    app_toast(a, dir == SPLIT_COLS ? "no room to split across"
                                   : "no room to split down");
    return;
  }
  split_node(a, n, dir, false);
}

/* Which way this pane wants to be cut: across its longer side, so the two halves
 * come out as square as the pane allows.
 *
 * "Longer" is a question about what you can *see*, and a cell is about twice as
 * tall as it is wide -- so 80x24 is wider than it is tall (80 against 48) while
 * 40x24 is not (40 against 48). `gap_aspect` is already this program's answer to
 * how many columns a row is worth, so it is the number used here rather than a
 * second constant meaning the same thing: a config that says cells are square gets
 * a square answer. */
static split_dir_t preferred_dir(const node_t *leaf) {
  uint16_t aspect = CFG.gap_aspect ? CFG.gap_aspect : 1;
  return (uint32_t)leaf->rect.w >= (uint32_t)leaf->rect.h * aspect ? SPLIT_COLS
                                                                   : SPLIT_ROWS;
}

/* Split whichever way there is room for, preferring the longer side.
 *
 * The fallback is the point: a pane that is wide but six rows tall wants cutting
 * across, and if that will not fit `split_fits` says so and the other axis is tried
 * before giving up. Refusing while a split was available would be the worse answer.
 * It does not pick quietly either -- one key that can do two things has to say
 * which it did. */
void split_focus_auto(app_t *a) {
  node_t *n = cur(a)->focus;
  if (!n) return;
  if (n->floating) {
    app_toast(a, "a floating pane cannot be split");
    return;
  }
  split_dir_t want = preferred_dir(n);
  split_dir_t other = want == SPLIT_COLS ? SPLIT_ROWS : SPLIT_COLS;
  split_dir_t dir;
  if (split_fits(n, want))
    dir = want;
  else if (split_fits(n, other))
    dir = other;
  else {
    app_toast(a, "no room to split");
    return;
  }
  split_node(a, n, dir, false);
  /* The same two words the border click uses for the same two outcomes. */
  app_toast(a, dir == SPLIT_COLS ? "split right" : "split down");
}

static node_t *first_leaf(node_t *n) {
  while (n && n->kind == NODE_SPLIT) n = n->kids[0];
  return n;
}

static void tab_remove(app_t *a, size_t ti) {
  node_free(a->tabs[ti].root);
  memmove(&a->tabs[ti], &a->tabs[ti + 1],
          (a->ntabs - ti - 1) * sizeof *a->tabs);
  a->ntabs--;
  /* The shift leaves a copy of the last tab in the slot it vacated -- its
   * `root` and `focus` among them, and both have just been freed. `cur(a)` is
   * `&a->tabs[a->cur]` with no bounds check, so on the way down to zero tabs
   * that copy is precisely what the next `cur(a)->focus` reads. Blank it: an
   * emptied app has an empty tab under the cursor, not the ghost of the one
   * that went. */
  memset(&a->tabs[a->ntabs], 0, sizeof *a->tabs);
  /* `cur` is a position, not an identity -- the same thing move_tab has to
   * recompute, for the same reason. A tab removed *before* the cursor slides
   * every later tab down one, so carrying the index across leaves the view
   * (and therefore the focus, and therefore the keyboard) in whichever tab
   * took that slot. A pane's program exiting is enough to trigger it, so the
   * tab you are typing into could change because something ended somewhere
   * you were not looking.
   *
   * Removing the cursor's own tab keeps the index deliberately: the tab that
   * slid into it is the next one along, which is where closing a tab should
   * leave you. The clamp is then only for the last tab in the strip. */
  if (ti < a->cur)
    a->cur--;
  else if (a->cur >= a->ntabs && a->ntabs)
    a->cur = a->ntabs - 1;
}

void close_leaf(app_t *a, node_t *leaf) {
  size_t ti = tab_of(a, leaf);
  if (ti == (size_t)-1) return;
  tab_t *t = &a->tabs[ti];
  node_t *p = leaf->parent;

  if (!p) { /* the tab's last pane: the tab goes with it */
    t->root = NULL;
    /* The focus has to be dropped with the tree, not left to be tidied by
     * whoever removes the tab: `a->quit` below is a request, not a barrier,
     * and the loop keeps serving commands until it is acted on. Anything that
     * asks for the focused pane in between would otherwise be handed this
     * node, which the next line frees. */
    t->focus = NULL;
    node_free(leaf);
    tab_remove(a, ti);
    if (a->ntabs == 0) a->quit = true;
    return;
  }

  size_t at = 0;
  while (at < p->nkids && p->kids[at] != leaf) at++;
  /* `leaf->parent` said p, so p must list it. If the two ever disagreed the
   * arithmetic below would underflow -- `p->nkids - at - 1` is unsigned -- and
   * memmove would be handed a length near SIZE_MAX. Refusing is the only safe
   * answer to a tree that contradicts itself. */
  if (at == p->nkids) return;
  memmove(&p->kids[at], &p->kids[at + 1],
          (p->nkids - at - 1) * sizeof *p->kids);
  p->nkids--;
  node_free(leaf);

  /* A split always holds two or more children -- the collapse below is what
   * keeps it true -- so there is a survivor to read. If one ever did hold a
   * single child, `p->kids[0]` here would still be the node freed above (the
   * memmove moved nothing) and the focus would be set to freed memory, so the
   * emptied split is answered rather than assumed away. */
  if (p->nkids == 0) {
    if (t->focus == leaf) t->focus = NULL;
    close_leaf(a, p);
    return;
  }

  node_t *survivor = p->kids[0];
  if (p->nkids == 1) { /* a split with one child is just that child */
    survivor->parent = p->parent;
    if (p->parent)
      replace_child(p->parent, p, survivor);
    else
      t->root = survivor;
    free(p->kids);
    free(p);
  }

  if (t->focus == leaf || t->focus == p) t->focus = first_leaf(survivor);
  layout(a);
}

struct reap {
  app_t *a;
  node_t *dead;
};
/* Does this pane's corpse stay? The label is the command it was given, and is
 * empty for a pane that is just a shell -- which is the whole distinction, and
 * it happens to already be recorded. */
static bool keep_corpse(const pane_t *p) {
  /* A pane opened to do one thing is done when that thing ends, whatever the
   * policy says about commands: you asked for an editor, not for a record of
   * having had one. */
  if (pane_ephemeral(p)) return false;
  switch (CFG.keep_dead) {
  case KEEP_DEAD_ALL: return true;
  case KEEP_DEAD_NONE: return false;
  default: return pane_label(p)[0] != 0;
  }
}

static void reap_cb(node_t *n, void *ud) {
  struct reap *r = ud;
  if (!r->dead && !pane_alive(n->pane) && !keep_corpse(n->pane)) r->dead = n;
}

/* Closing a pane whose program exited is a *policy*, not bookkeeping.
 *
 * A pane that was given a command keeps its corpse: the error is worth
 * reading and [re-run] is worth having. A pane that is a shell goes when you
 * type `exit`, because that is what typing `exit` means. `keep_dead` moves
 * the line either way. */
void app_reap(app_t *a) {
  ensure_config();
  for (;;) {
    struct reap r = {a, NULL};
    walk_all(a, reap_cb, &r);
    if (!r.dead) break;
    close_leaf(a, r.dead);
    if (a->ntabs == 0) break;
  }
}

uint32_t app_new_tab(app_t *a, const char *name) {
  tab_t *t = tab_add(a, name);
  node_t *leaf = leaf_new(a);
  if (!leaf) {
    a->ntabs--;
    return 0;
  }
  t->root = leaf;
  t->focus = leaf;
  a->cur = a->ntabs - 1;
  layout(a);
  return t->id;
}

bool app_select_tab(app_t *a, size_t index) {
  if (index >= a->ntabs) return false;
  a->cur = index;
  layout(a);
  return true;
}

bool app_select_tab_id(app_t *a, uint32_t id) {
  for (size_t i = 0; i < a->ntabs; i++)
    if (a->tabs[i].id == id) return app_select_tab(a, i);
  return false;
}

void app_cycle_tab(app_t *a, int delta) {
  if (a->ntabs < 2) return;
  long n = (long)a->ntabs;
  a->cur = (size_t)(((long)a->cur + delta % n + n) % n);
  layout(a);
}

size_t app_tab_count(const app_t *a) { return a->ntabs; }

bool app_close_tab(app_t *a, uint32_t id) {
  for (size_t i = 0; i < a->ntabs; i++) {
    if (a->tabs[i].id != id) continue;
    tab_remove(a, i);
    if (a->ntabs == 0)
      a->quit = true;
    else
      layout(a);
    return true;
  }
  return false;
}

/* D8's trust model: a purpose declared by a layout outranks an in-band one and
 * cannot be overridden, so `cat hostile.txt` in a pane cannot relabel a
 * project tab. `declared` is only ever true on the control path.
 *
 * Clearing a declared purpose *unlocks* it. Setting it to nothing means "this
 * pane has no purpose of mine", and a lock held over an empty string would be
 * the one state nobody can get out of -- the program can no longer label
 * itself and there is nothing there to have outranked it. Same shape as
 * clearing a pane's name, which hands the title back to the program. */
static void set_purpose(char *slot, size_t cap, bool *locked,
                        const char *purpose, bool declared) {
  sanitise_purpose(purpose, slot, cap);
  if (declared) *locked = slot[0] != 0;
}

/* `id` 0 is the focused pane, and the tab you are looking at, the way it is
 * everywhere else a verb takes one (`close`, `rerun`, `clear-shaders`). It was
 * the one addressable thing that refused it, which read as "that purpose is
 * not allowed" rather than "say which pane". */
bool app_set_pane_purpose(app_t *a, uint32_t id, const char *purpose,
                          bool declared) {
  node_t *found = NULL;
  if (!id) {
    found = cur(a)->focus;
  } else {
    struct byid b = {id, NULL};
    walk_all(a, byid_cb, &b);
    found = b.found;
  }
  if (!found) return false;
  if (found->purpose_locked && !declared) return false;
  set_purpose(found->purpose, sizeof found->purpose, &found->purpose_locked,
              purpose, declared);
  return true;
}

bool app_set_tab_purpose(app_t *a, uint32_t id, const char *purpose,
                         bool declared) {
  tab_t *t = id ? NULL : cur(a);
  for (size_t i = 0; !t && i < a->ntabs; i++)
    if (a->tabs[i].id == id) t = &a->tabs[i];
  if (!t) return false;
  if (t->purpose_locked && !declared) return false;
  set_purpose(t->purpose, sizeof t->purpose, &t->purpose_locked, purpose,
              declared);
  return true;
}

tab_t *tab_by_id(app_t *a, uint32_t id) {
  for (size_t i = 0; i < a->ntabs; i++)
    if (a->tabs[i].id == id) return &a->tabs[i];
  return NULL;
}

size_t tab_index(app_t *a, uint32_t id) {
  for (size_t i = 0; i < a->ntabs; i++)
    if (a->tabs[i].id == id) return i;
  return (size_t)-1;
}

/* Move a tab to another position in the strip.
 *
 * A list operation on a list: the strip *is* the order, so there is no
 * separate ordering to keep in sync with it. `cur` is a position rather than
 * an identity, so it has to be recomputed here — carrying it across a move
 * would leave you looking at whichever tab slid into the index you used to
 * be at, which is the kind of bug that only shows up in front of someone. */
void move_tab(app_t *a, size_t from, size_t to) {
  if (from == to || from >= a->ntabs || to >= a->ntabs) return;
  tab_t moved = a->tabs[from];
  if (from < to)
    memmove(&a->tabs[from], &a->tabs[from + 1], (to - from) * sizeof *a->tabs);
  else
    memmove(&a->tabs[to + 1], &a->tabs[to], (from - to) * sizeof *a->tabs);
  a->tabs[to] = moved;

  if (a->cur == from)
    a->cur = to;
  else if (a->cur > from && a->cur <= to)
    a->cur--;
  else if (a->cur >= to && a->cur < from)
    a->cur++;
}

bool app_move_tab(app_t *a, uint32_t id, size_t index) {
  size_t from = tab_index(a, id);
  if (from == (size_t)-1 || index >= a->ntabs) return false;
  move_tab(a, from, index);
  return true;
}

bool app_set_tab_name(app_t *a, uint32_t id, const char *name) {
  for (size_t i = 0; i < a->ntabs; i++)
    if (a->tabs[i].id == id) {
      snprintf(a->tabs[i].name, sizeof a->tabs[i].name, "%s", name);
      return true;
    }
  return false;
}

/* Control-API verbs that address a pane by id, rather than "the focused one".
 * They select the pane's tab first, so scripting a background tab works. */
node_t *pane_by_id(app_t *a, uint32_t id) {
  struct byid b = {id, NULL};
  walk_all(a, byid_cb, &b);
  return b.found;
}

/* Naming a pane, for the double-click gesture and for a script: 0 is the focused
 * one, and an empty name clears it.
 *
 * This is the whole answer to a program that keeps setting a title it stopped
 * meaning -- an agent still spinning the summary of a task it finished, say.
 * `pane_title` prefers a name only while there is one, so what a person or a
 * script wrote outranks the program's own until they hand it back. Naming does
 * not select the pane's tab, unlike the verbs that rearrange things: a label is
 * not a reason to move what somebody is looking at. */
bool app_set_pane_name(app_t *a, uint32_t id, const char *name) {
  node_t *n = id ? pane_by_id(a, id) : cur(a)->focus;
  if (!n) return false;
  pane_set_name(n->pane, name);
  return true;
}

bool app_minimize(app_t *a, uint32_t id) {
  node_t *n = id ? pane_by_id(a, id) : cur(a)->focus;
  if (!n || n->minimized) return false;
  size_t ti = tab_of(a, n);
  if (ti == (size_t)-1) return false;

  /* Refused if it would leave nothing on screen. A tab showing no panes at all
   * has no way back that is discoverable from the tab, and "everything is put
   * away" is not a state worth being able to reach by accident. A float does
   * not count as something to show: it needs a tiled backdrop under it, the
   * same invariant app_toggle_float holds. */
  node_t *next = NULL;
  node_t *leaves[64];
  size_t nl = collect_leaves(a->tabs[ti].root, leaves, 64, 0);
  for (size_t i = 0; i < nl; i++)
    if (leaves[i] != n && !leaves[i]->minimized && !leaves[i]->floating) {
      next = leaves[i];
      break;
    }
  if (!next) return false;

  n->minimized = true;
  /* A zoom naming this pane must end with it: left standing, the layout would
   * solo a pane the strip now holds — filling the tab and put away at once. */
  if (a->tabs[ti].zoom == n->id) a->tabs[ti].zoom = 0;
  /* Focus has to leave, or the rule that a focused pane is never minimised
   * would undo this on the next frame. */
  if (a->tabs[ti].focus == n) a->tabs[ti].focus = next;
  layout_tab(a, ti); /* an explicit id in another tab must not select it */
  return true;
}

bool app_toggle_zoom(app_t *a, uint32_t id) {
  node_t *n = id ? pane_by_id(a, id) : cur(a)->focus;
  if (!n) return false;
  size_t ti = tab_of(a, n);
  if (ti == (size_t)-1) return false;
  /* Zooming focuses the pane *within its own tab*. It need not pull the
   * current view to a background tab when addressed by id. */
  a->tabs[ti].zoom = a->tabs[ti].zoom == n->id ? 0 : n->id;
  a->tabs[ti].focus = n;
  layout_tab(a, ti);
  return true;
}

bool app_pane_zoomed(app_t *a, uint32_t id) {
  return a->ntabs && cur(a)->zoom == id && id != 0;
}

/* Lift a pane out of the layout, or put it back in the seat it kept.
 *
 * Floating on puts it in the centre of the tab, always: the pop to the
 * middle is what says the float *happened* — a pane lifted in place looks
 * like a pane whose neighbours flinched. The size is the one remembered
 * from the last time a hand shaped it, or the pane's own, a cell in from
 * where it stood; only the position is opinionated, because the position is
 * the announcement. Floating off keeps the size for next time. */
bool app_toggle_float(app_t *a, uint32_t id) {
  node_t *n = id ? pane_by_id(a, id) : (a->ntabs ? cur(a)->focus : NULL);
  if (!n || n->kind != NODE_LEAF) return false;
  size_t ti = tab_of(a, n);
  if (ti == (size_t)-1) return false;

  if (n->floating) {
    n->floating = false;
  } else {
    /* The backdrop must keep a pane: a tab that is only an overlay is an
     * overlay over nothing. Same guard as minimising, tightened to tiled
     * panes — another float is not something to float over. */
    node_t *leaves[64];
    size_t nl = collect_leaves(a->tabs[ti].root, leaves, 64, 0);
    bool backed = false;
    for (size_t i = 0; i < nl; i++)
      if (leaves[i] != n && !leaves[i]->minimized && !leaves[i]->floating)
        backed = true;
    if (!backed) return false;

    n->minimized = false; /* a minimised pane floated is a pane brought back */
    n->floating = true;
    n->raised = ++a->raise_seq;
    uint16_t w = n->float_rect.w, h = n->float_rect.h;
    if (!w && n->rect.w > 4 && n->rect.h > 4) {
      w = (uint16_t)(n->rect.w - 2);
      h = (uint16_t)(n->rect.h - 2);
    }
    if (w) {
      rect_t area = tab_area(a);
      if (w > area.w) w = area.w;
      if (h > area.h) h = area.h;
      n->float_rect = (rect_t){(uint16_t)(area.x + (area.w - w) / 2),
                               (uint16_t)(area.y + (area.h - h) / 2), w, h};
    }
    /* w == 0 (a pane too small to measure): float_clamp's own centred
     * default answers the same question at two thirds of the area. */
  }
  /* In the viewed tab it takes focus; in a background tab it only updates
   * that tab's focus. A control command naming another pane is not a request
   * to move the human's view there. */
  a->tabs[ti].focus = n;
  layout_tab(a, ti);
  return true;
}

bool app_pane_floating(app_t *a, uint32_t id) {
  node_t *n = id ? pane_by_id(a, id) : (a->ntabs ? cur(a)->focus : NULL);
  return n && n->floating;
}

/* Is there a pane with this id at all, in any tab. So a reply can tell "gone"
 * apart from "empty", which are the same answer to a caller reading text. */
bool app_pane_exists(app_t *a, uint32_t id) {
  node_t *n = id ? pane_by_id(a, id) : (a->ntabs ? cur(a)->focus : NULL);
  return n && n->kind == NODE_LEAF;
}

/* Float a pane *at* a rect: the script's version of the drag. Already
 * floating, it is re-placed without a toggle — a placement is a statement
 * about where, not about whether — and the intent is kept exactly as asked
 * rather than written back clamped: a script that places at 500,500 on an
 * 80-column session means "the far corner", and the layout clamps the drawn
 * rect every frame the way it always does. Zero width or height means "keep
 * what it has", so a caller can move without resizing. */
bool app_float_place(app_t *a, uint32_t id, long x, long y, long w, long h) {
  node_t *n = id ? pane_by_id(a, id) : (a->ntabs ? cur(a)->focus : NULL);
  if (!n || n->kind != NODE_LEAF) return false;
  if (!n->floating && !app_toggle_float(a, id)) return false;
  rect_t want = n->float_rect;
  if (w > 0) want.w = (uint16_t)w;
  if (h > 0) want.h = (uint16_t)h;
  if (x >= 0) want.x = (uint16_t)x;
  if (y >= 0) want.y = (uint16_t)y;
  n->float_rect = want;
  layout_tab(a, tab_of(a, n));
  return true;
}

/* An explicit move or resize is the user authoring the intent, so unlike a
 * terminal resize it *does* write back: the delta is applied to the rect as
 * drawn — what you grabbed is what moves, even when an older intent is
 * currently clamped — and after the layout has clamped the result, the
 * clamped answer becomes the intent. Where you see it is where it stays.
 *
 * Refused while the float is not being drawn as a float: a flattened tab
 * shows it as a row and a zoomed tab hides it, and writing either of those
 * rects back as intent would destroy the place it returns to. */
static bool float_editable(app_t *a, node_t *n) {
  return n && n->floating && !n->minimized && !n->hidden && !n->collapsed &&
         !a->flattened && !cur(a)->zoom;
}

void float_move(app_t *a, node_t *n, int dx, int dy) {
  if (!float_editable(a, n) || (!dx && !dy)) return;
  int x = (int)n->rect.x + dx, y = (int)n->rect.y + dy;
  n->float_rect = (rect_t){(uint16_t)(x < 0 ? 0 : x), (uint16_t)(y < 0 ? 0 : y),
                           n->rect.w, n->rect.h};
  layout(a);
  if (float_editable(a, n)) n->float_rect = n->rect;
}

/* Only the grabbed edges move. Each one stops at the area's wall and at the
 * floor, and the opposite edge stays exactly where it is — the general
 * clamp would keep the *size* by sliding the rect, which turns "drag the
 * right edge past the wall" into the whole window walking left. An edge you
 * are holding pinning at the wall is what a hand expects. */
void float_resize(app_t *a, node_t *n, unsigned edges, int dx, int dy) {
  if (!float_editable(a, n) || !edges || (!dx && !dy)) return;
  rect_t area = tab_area(a);
  int left = n->rect.x, top = n->rect.y;
  int right = n->rect.x + n->rect.w, bottom = n->rect.y + n->rect.h;
  int ax1 = area.x + area.w, ay1 = area.y + area.h;
  if (edges & FEDGE_L) {
    left += dx;
    if (left < area.x) left = area.x;
    if (left > right - MIN_PANE_COLS) left = right - MIN_PANE_COLS;
  }
  if (edges & FEDGE_R) {
    right += dx;
    if (right > ax1) right = ax1;
    if (right < left + MIN_PANE_COLS) right = left + MIN_PANE_COLS;
  }
  if (edges & FEDGE_T) {
    top += dy;
    if (top < area.y) top = area.y;
    if (top > bottom - MIN_PANE_ROWS) top = bottom - MIN_PANE_ROWS;
  }
  if (edges & FEDGE_B) {
    bottom += dy;
    if (bottom > ay1) bottom = ay1;
    if (bottom < top + MIN_PANE_ROWS) bottom = top + MIN_PANE_ROWS;
  }
  if (left < 0) left = 0;
  if (top < 0) top = 0;
  n->float_rect = (rect_t){(uint16_t)left, (uint16_t)top,
                           (uint16_t)(right - left), (uint16_t)(bottom - top)};
  layout(a);
  if (float_editable(a, n)) n->float_rect = n->rect;
}

/* Which edges of a float a grab at (mx, my) would move: the cell on the
 * left border is the left edge, a bottom corner is two edges at once. One
 * derivation shared by the press, the hover hint and the guide, so what is
 * promised, what is painted and what the drag does cannot disagree — the
 * hit-list rule, applied to geometry. */
uint8_t float_edges_at(const node_t *n, uint16_t mx, uint16_t my) {
  rect_t r = n->rect;
  uint8_t e = 0;
  if (mx <= r.x)
    e |= FEDGE_L;
  else if (mx >= (uint16_t)(r.x + r.w - 1))
    e |= FEDGE_R;
  if (my <= r.y)
    e |= FEDGE_T;
  else if (my >= (uint16_t)(r.y + r.h - 1))
    e |= FEDGE_B;
  return e;
}

/* The keyboard's move, one gap-aspect-square step per press, so a nudge
 * looks the same distance on both axes. False when the focus is not a
 * float, which hands the keys back to the boundary they usually move. */
bool focus_float_move(app_t *a, int dx, int dy) {
  node_t *n = a->ntabs ? cur(a)->focus : NULL;
  if (!n || !n->floating) return false;
  int aspect = CFG.gap_aspect ? CFG.gap_aspect : 2;
  float_move(a, n, dx * aspect, dy);
  return true;
}

/* Grow or shrink a focused float about its own centre, one gap-aspect
 * square per side per press: `+` makes it bigger in every direction, `-`
 * smaller, and the pane stays where you were looking. Pinned by the area
 * and floored like every other float edit; the centre only drifts when a
 * wall or the floor stops one side and not the other. False when the focus
 * is not a float. */
bool focus_float_grow(app_t *a, int sign) {
  node_t *n = a->ntabs ? cur(a)->focus : NULL;
  if (!n || !n->floating) return false;
  if (!float_editable(a, n)) return true; /* a float, just not editable now */
  rect_t area = tab_area(a);
  int aspect = CFG.gap_aspect ? CFG.gap_aspect : 2;
  int w = (int)n->rect.w + sign * 2 * aspect;
  int h = (int)n->rect.h + sign * 2;
  if (w < MIN_PANE_COLS) w = MIN_PANE_COLS;
  if (w > area.w) w = area.w;
  if (h < MIN_PANE_ROWS) h = MIN_PANE_ROWS;
  if (h > area.h) h = area.h;
  int x = (int)n->rect.x + ((int)n->rect.w - w) / 2;
  int y = (int)n->rect.y + ((int)n->rect.h - h) / 2;
  if (x < area.x) x = area.x;
  if (y < area.y) y = area.y;
  if (x + w > area.x + area.w) x = area.x + area.w - w;
  if (y + h > area.y + area.h) y = area.y + area.h - h;
  n->float_rect = (rect_t){(uint16_t)x, (uint16_t)y, (uint16_t)w, (uint16_t)h};
  layout(a);
  if (float_editable(a, n)) n->float_rect = n->rect;
  return true;
}

/* A new floating shell: the throwaway terminal. The pane is real — it has a
 * seat in the tree beside the focused pane, so un-floating it lands
 * somewhere sensible and closing it is `close_leaf` like anyone — it simply
 * starts life lifted, centred at the never-placed default size. A shell
 * closes when you type `exit` (D14), which is what makes it throwaway
 * without any new machinery saying so. */
uint32_t app_new_float(app_t *a) {
  node_t *beside = a->ntabs ? cur(a)->focus : NULL;
  if (!beside || beside->kind != NODE_LEAF) return 0;
  char cwdbuf[4096];
  const char *cwd = live_cwd(beside->pane, cwdbuf, sizeof cwdbuf);
  node_t *fresh = leaf_new_ex(a, default_argv(a), cwd, false, "");
  if (!fresh) return 0;
  place_beside(a, cur(a), beside, fresh, preferred_dir(beside), false);
  fresh->floating = true;
  fresh->raised = ++a->raise_seq;
  /* float_rect stays zero: the centred two-thirds default. */
  cur(a)->focus = fresh;
  layout(a);
  return fresh->id;
}

void app_set_session(app_t *a, const char *name) {
  snprintf(a->session, sizeof a->session, "%s", name ? name : "");
}

bool app_focus_pane(app_t *a, uint32_t id) {
  node_t *n = pane_by_id(a, id);
  if (!n) return false;
  size_t ti = tab_of(a, n);
  if (ti == (size_t)-1) return false;
  a->cur = ti;
  a->tabs[ti].focus = n;
  layout(a);
  return true;
}

bool app_split_pane(app_t *a, uint32_t id, bool rows) {
  split_pane_t o = {.id = id, .rows = rows, .focus = true};
  return app_split_pane_ex(a, &o);
}

bool app_split_pane_ex(app_t *a, split_pane_t *o) {
  if (!o) return false;
  o->out_id = 0;
  if (!a->ntabs) return false;
  node_t *leaf = o->id ? pane_by_id(a, o->id) : cur(a)->focus;
  if (!leaf || leaf->kind != NODE_LEAF) return false;
  /* Refused, not quietly ignored: a script declaring it wants a pane beside
   * a float would otherwise get an ok and no pane. */
  if (leaf->floating) return false;
  /* The pane's tab, not the tab on screen. The whole point of the verb is that
   * a caller splitting *itself* is usually not the one being looked at. */
  size_t ti = tab_of(a, leaf);
  if (ti == (size_t)-1) return false;
  tab_t *t = &a->tabs[ti];

  /* A new pane opens where the pane it came out of *is* (see split_node_with),
   * unless the caller named somewhere else. */
  char cwdbuf[4096];
  const char *cwd =
      o->cwd && *o->cwd ? o->cwd : live_cwd(leaf->pane, cwdbuf, sizeof cwdbuf);
  bool ran = o->command && *o->command;
  /* The shell spelling a layout's `command=` uses, so "a pane running this"
   * means the same thing however the pane was asked for. */
  const char *argv[4] = {SLOSH_SHELL_DEFAULT, SLOSH_SHELL_CFLAG, o->command,
                         NULL};
  node_t *fresh = ran ? leaf_new_ex(a, argv, cwd, false, o->command)
                      : leaf_new_ex(a, default_argv(a), cwd, false, "");
  if (!fresh) return false;

  place_beside(a, t, leaf, fresh, o->rows ? SPLIT_ROWS : SPLIT_COLS, false);
  /* Declared, so the pane cannot relabel itself out from under the caller
   * holding it as a handle. The pane is new, so there is nothing to refuse. */
  if (o->purpose && *o->purpose)
    app_set_pane_purpose(a, fresh->id, o->purpose, true);
  if (o->focus) {
    a->cur = ti;
    t->focus = fresh;
  }
  /* A pane's size comes from a layout pass, and `focus:false` means nobody is
   * going to look at this tab and give it one -- the same reason apply-layout
   * lays out the tabs it built. Without it the pane runs at 1x1. */
  layout_tab(a, ti);
  o->out_id = fresh->id;
  return true;
}

/* Take a leaf out of its tree and leave it whole: the surgery `close_leaf` does,
 * without the funeral. The pane keeps running the whole time -- nothing is
 * re-spawned by a move, which is the entire point of moving it rather than opening
 * one somewhere else and closing this.
 *
 * `*emptied` says the tab has nothing left in it. Removing it is the caller's, not
 * because that is tidier but because removing a tab shifts every index after it,
 * and a caller holding one has to know. */
static bool detach_leaf(app_t *a, node_t *leaf, size_t *from, bool *emptied) {
  size_t ti = tab_of(a, leaf);
  if (ti == (size_t)-1) return false;
  tab_t *t = &a->tabs[ti];
  *from = ti;
  *emptied = false;

  /* Nothing about this pane should still say where it used to be. A zoom is the
   * tab's opinion about one of its panes, and a minimised pane is one this tab put
   * away; carried across, the first would zoom a pane that has left and the second
   * would land the arrival in a strip nobody asked for. A float is one this tab
   * lifted, and it would arrive hovering over a layout that never saw it. */
  if (t->zoom == leaf->id) t->zoom = 0;
  leaf->minimized = false;
  leaf->floating = false;

  node_t *p = leaf->parent;
  if (!p) {
    t->root = NULL;
    t->focus = NULL;
    *emptied = true;
    return true;
  }

  size_t at = 0;
  while (at < p->nkids && p->kids[at] != leaf) at++;
  memmove(&p->kids[at], &p->kids[at + 1],
          (p->nkids - at - 1) * sizeof *p->kids);
  p->nkids--;
  leaf->parent = NULL;

  node_t *survivor = p->kids[0];
  if (p->nkids == 1) { /* a split with one child is just that child */
    survivor->parent = p->parent;
    if (p->parent)
      replace_child(p->parent, p, survivor);
    else
      t->root = survivor;
    free(p->kids);
    free(p);
  }
  if (t->focus == leaf || t->focus == p) t->focus = first_leaf(survivor);
  return true;
}

/* Move a pane into another tab, beside whatever that tab has focused.
 *
 * 0 means the focused pane, as everywhere. The destination is named by *id* rather
 * than index on purpose: emptying the source tab removes it, and every index after
 * it moves -- an id survives that and an index quietly means a different tab.
 *
 * False when there is nothing to do or nowhere to do it: no such pane, no such tab,
 * or the pane is already in that tab. The tab you are looking at does not change;
 * whether a caller follows the pane is a question about intent, and this is the
 * mechanism. */
bool app_move_pane_to_tab(app_t *a, uint32_t pane_id, uint32_t tab_id,
                          bool rows) {
  return app_move_pane_beside(a, pane_id, tab_id, 0, rows, true);
}

/* The same move, told exactly where to land and whether to take focus there.
 *
 * `beside` is the pane in the destination to split, rather than "whatever that
 * tab has focused": a program moving a pane in beside *itself* knows which
 * pane that is, and the tab's focus is a fact about the last person who looked
 * at it. `take_focus` false leaves focus where it was, which is what a caller
 * doing background work wants -- focusing the moved pane also selects its tab
 * (see app_focus_pane), so a move used to end with the view somewhere nobody
 * asked for. `beside` 0 keeps the old behaviour. */
bool app_move_pane_beside(app_t *a, uint32_t pane_id, uint32_t tab_id,
                          uint32_t beside_id, bool rows, bool take_focus) {
  node_t *leaf = pane_id ? pane_by_id(a, pane_id) : cur(a)->focus;
  if (!leaf || leaf->kind != NODE_LEAF) return false;
  tab_t *dest = tab_by_id(a, tab_id);
  if (!dest || !dest->root) return false;
  /* A `beside` that is not in the destination tab is a caller with the wrong
   * idea of where things are; refusing beats silently landing elsewhere. */
  node_t *want = beside_id ? pane_by_id(a, beside_id) : NULL;
  if (beside_id && (!want || want->kind != NODE_LEAF ||
                    tab_of(a, want) != (size_t)(dest - a->tabs)))
    return false;
  uint32_t want_id = beside_id;
  size_t src_ti = tab_of(a, leaf);
  if (src_ti == (size_t)-1 || &a->tabs[src_ti] == dest) return false;

  uint32_t dest_id = dest->id, cur_id = a->tabs[a->cur].id;
  size_t from;
  bool emptied = false;
  if (!detach_leaf(a, leaf, &from, &emptied)) return false;
  if (emptied) tab_remove(a, from);

  /* Re-found by id, because the removal above may have moved it. */
  dest = tab_by_id(a, dest_id);
  if (!dest) { /* cannot happen: the destination is not the tab we emptied */
    node_free(leaf);
    return false;
  }
  /* Re-found by id for the same reason the tab was: the removal above can have
   * moved the node array under us. */
  node_t *beside = want_id ? pane_by_id(a, want_id) : NULL;
  if (!beside) beside = dest->focus ? dest->focus : first_leaf(dest->root);
  node_t *had_focus = dest->focus;
  place_beside(a, dest, beside, leaf, rows ? SPLIT_ROWS : SPLIT_COLS, false);
  dest->focus = take_focus ? leaf : (had_focus ? had_focus : leaf);
  /* The destination may not be the tab on screen, and the pane that just
   * arrived needs a size either way: a program told it is 1x1 draws into one
   * cell and has no reason to ask again. */
  layout_tab(a, (size_t)(dest - a->tabs));

  /* Stay where we were looking, unless that tab is the one that just went. */
  for (size_t i = 0; i < a->ntabs; i++)
    if (a->tabs[i].id == cur_id) a->cur = i;
  layout(a);
  return true;
}

/* The same, into a tab of its own. Returns the new tab's id, or 0.
 *
 * Worth having as its own call rather than "move to a tab you make first": a pane
 * that is the only thing in its tab would otherwise have its tab removed from under
 * the new one, and the order in which those two happen is exactly the bug. */
uint32_t app_move_pane_to_new_tab(app_t *a, uint32_t pane_id,
                                  const char *name) {
  node_t *leaf = pane_id ? pane_by_id(a, pane_id) : cur(a)->focus;
  if (!leaf || leaf->kind != NODE_LEAF) return 0;
  size_t src_ti = tab_of(a, leaf);
  if (src_ti == (size_t)-1) return 0;
  /* A pane alone in its tab is already in a tab of its own. */
  if (!leaf->parent) return 0;

  uint32_t cur_id = a->tabs[a->cur].id;
  size_t from;
  bool emptied = false;
  if (!detach_leaf(a, leaf, &from, &emptied)) return 0;
  if (emptied) tab_remove(a, from);

  tab_t *t = tab_add(a, name);
  t->root = leaf;
  t->focus = leaf;
  leaf->parent = NULL;
  leaf->weight = WEIGHT_UNIT;
  uint32_t id = t->id;

  for (size_t i = 0; i < a->ntabs; i++)
    if (a->tabs[i].id == cur_id) a->cur = i;
  layout(a);
  return id;
}

bool app_close_pane(app_t *a, uint32_t id) {
  node_t *n = id ? pane_by_id(a, id) : cur(a)->focus;
  if (!n) return false;
  close_leaf(a, n);
  return true;
}

/* Run a dead pane's command again, in the pane it died in.
 *
 * The pane is the same pane throughout — same id, same place in the tree,
 * same terminal — so nothing that referred to it has to be told anything, and
 * the run that ended stays above the new one in its scrollback. A suspended
 * pane is started rather than restarted, because "run the thing this pane is
 * for" is the same request either way. */
/* Open the config in $EDITOR, in a pane of its own.
 *
 * The whole point is the loop: edit, save, watch the session change under you,
 * edit again. Anything that makes you leave the session to do it -- another
 * terminal, or remembering where the file lives -- is friction in the middle
 * of the one workflow the config watcher exists for.
 *
 * The pane is ephemeral: quit the editor and it is gone. You asked for an
 * editor, not for a record of having had one. */
bool app_edit_config(app_t *a) {
  node_t *n = a->ntabs ? cur(a)->focus : NULL;
  if (!n) return false;

  const char *path = config_default_path();

  /* An editor opened on a file that is not there is a blank buffer, and a
   * blank buffer does not tell you what you can set. So write the defaults
   * out first: every knob with its default, generated from the code rather
   * than from a copy of it. Only when there is nothing there --
   * this must never touch a config somebody has written. */
  if (access(path, F_OK) != 0) {
    char dir[1024];
    snprintf(dir, sizeof dir, "%s", path);
    char *slash = strrchr(dir, '/');
    if (slash) {
      *slash = 0;
      path_mkdirs(dir);
    }
    FILE *f = fopen(path, "wx"); /* x: lose the race rather than an edit */
    if (f) {
      char *text = config_dump_defaults();
      fputs(text, f);
      free(text);
      fclose(f);
      app_toast(a, "wrote a starting config");
    }
  }

  const char *editor =
      CFG.editor && *CFG.editor ? CFG.editor : getenv("EDITOR");
  /* vi is the one editor a POSIX system is required to have. Better a wrong
   * guess you can see and change than a pane that opens empty. */
  if (!editor || !*editor) editor = "vi";

  char cmd[1024];
#ifdef _WIN32
  /* Windows has no editor it is *required* to have, and the obvious fallback
   * is the wrong shape: notepad is a GUI program, so a pane running it draws
   * nothing and looks broken. Prefer whichever console editor is actually
   * installed -- including `edit`, which recent Windows ships itself -- and
   * only then fall back to opening a window.
   *
   * `editor` here is still whatever EDITOR or the config asked for; the search
   * only runs when nothing was asked for, or when the POSIX default of `vi`
   * came through and would not exist. */
  bool windowed = false;
  if (!editor || !*editor || strcmp(editor, "vi") == 0) {
    /* Editors somebody chose to install come first: having fetched nvim is a
     * statement of preference, and Windows' own editor is not. `edit` --
     * Microsoft Edit -- is last of the console editors because it is the one
     * that arrives on its own, and so says nothing about what you want.
     *
     * It is still much the better fallback: it is a console program, so it
     * fills the pane like any other editor, and a first-time user gets
     * something usable without installing anything. It only ships from
     * Windows 11 24H2 onwards, though, which is why notepad remains behind
     * it rather than being replaced by it. */
    static const char *const consoles[] = {"nvim",  "vim", "vi",   "nano",
                                           "micro", "hx",  "edit", NULL};
    editor = NULL;
    for (int i = 0; consoles[i] && !editor; i++)
      if (sl_which(consoles[i])) editor = consoles[i];
    if (!editor) {
      editor = "notepad";
      windowed = true;
    }
  }
  /* cmd.exe does not treat single quotes as quoting, and the path is handed
   * over in Windows spelling -- slosh joins with '/', $HOME arrives with '\\',
   * and a GUI editor rejects the mixture outright. */
  char native[PATH_MAX];
  snprintf(cmd, sizeof cmd, "%s \"%s\"", editor,
           sl_path_native(path, native, sizeof native));
  if (windowed)
    app_toast(a, "no console editor found: opened the config in notepad");
#else
  snprintf(cmd, sizeof cmd, "%s '%s'", editor, path);
#endif
  const char *argv[] = {SLOSH_SHELL_DEFAULT, SLOSH_SHELL_CFLAG, cmd, NULL};

  /* Down rather than across: a config file is lines, and half the width of a
   * pane is a worse place to read them than half the height. */
  if (!split_fits(n, SPLIT_ROWS)) {
    app_toast(a, "no room to split down");
    return false;
  }
  node_t *fresh = split_node_with(a, n, SPLIT_ROWS, false, argv, cmd);
  if (!fresh) return false;
  pane_set_ephemeral(fresh->pane, true);
  return true;
}

/* ---- opening a path ------------------------------------------------------ *
 *
 * The text half -- where a path starts, what `:12:5` means, how each editor is
 * told the line -- is src/openpath.c, which knows nothing about panes. This is
 * the half that does: which directories a relative path could have meant, and
 * where the editor's pane goes. */

/* Where a relative path printed in this pane could be relative to, best guess
 * first: the job running in it now (a `make` in a subdirectory prints paths
 * from there), the shell, where the pane was started, and the git root above
 * each -- `git diff` and `make -C` print from the root. */
typedef struct {
  char buf[6][4096];
  const char *dirs[6];
  size_t n;
} open_dirs_t;

static void dirs_add(open_dirs_t *d, const char *dir) {
  if (!dir || !*dir || d->n >= 6) return;
  for (size_t i = 0; i < d->n; i++)
    if (strcmp(d->dirs[i], dir) == 0) return;
  snprintf(d->buf[d->n], sizeof d->buf[d->n], "%s", dir);
  d->dirs[d->n] = d->buf[d->n];
  d->n++;
}

static void open_dirs(const pane_t *p, open_dirs_t *d) {
  d->n = 0;
  char tmp[4096], root[4096];
  const char *fg = pid_cwd(pane_foreground_pid(p), tmp, sizeof tmp);
  dirs_add(d, fg);
  const char *sh = pid_cwd(pane_pid(p), tmp, sizeof tmp);
  dirs_add(d, sh);
  dirs_add(d, pane_start_cwd(p));
  size_t here = d->n;
  for (size_t i = 0; i < here; i++)
    if (openpath_git_root(d->dirs[i], root, sizeof root)) dirs_add(d, root);
}

/* Put a new pane running `argv` where `open_in` says, relative to `leaf`.
 * A split that will not fit -- or a source pane that floats, which has no
 * side to split -- becomes a float rather than a refusal: you asked to see
 * the file, and "no room" is the one answer that does not show it. */
static node_t *open_place(app_t *a, node_t *leaf, const char *const argv[],
                          const char *cwd, const char *label, const char *name,
                          bool focus) {
  size_t ti = tab_of(a, leaf);
  if (ti == (size_t)-1) return NULL;

  node_t *fresh = leaf_new_ex(a, argv, cwd, false, label);
  if (!fresh) return NULL;

  if (CFG.open_in == OPEN_IN_TAB) {
    tab_t *t = tab_add(a, name);
    t->root = fresh;
    t->focus = fresh;
    if (focus) a->cur = a->ntabs - 1;
    layout_tab(a, a->ntabs - 1);
    layout(a);
    return fresh;
  }

  tab_t *t = &a->tabs[ti];
  bool floated = CFG.open_in == OPEN_IN_FLOAT || leaf->floating;
  if (!floated) {
    split_dir_t d = preferred_dir(leaf);
    if (!split_fits(leaf, d)) d = d == SPLIT_COLS ? SPLIT_ROWS : SPLIT_COLS;
    if (split_fits(leaf, d))
      place_beside(a, t, leaf, fresh, d, false);
    else
      floated = true;
  }
  if (floated) {
    place_beside(a, t, leaf, fresh, preferred_dir(leaf), false);
    fresh->floating = true;
    fresh->raised = ++a->raise_seq;
  }
  if (focus) {
    a->cur = ti;
    t->focus = fresh;
  }
  layout_tab(a, ti);
  layout(a);
  return fresh;
}

bool app_open_path(app_t *a, open_path_t *o) {
  if (!o) return false;
  o->out_id = 0;
  o->resolved[0] = 0;
  if (!a->ntabs || !o->path || !*o->path) return false;
  node_t *leaf = o->from ? pane_by_id(a, o->from) : cur(a)->focus;
  if (!leaf || leaf->kind != NODE_LEAF) return false;

  open_dirs_t dirs;
  open_dirs(leaf->pane, &dirs);

  long line = o->line, col = o->col;
  if (!openpath_resolve(o->path, dirs.dirs, dirs.n, o->resolved,
                        sizeof o->resolved)) {
    /* `src/app.c:1450` as one string: the way a person (or an agent) quotes
     * a location, so the verb takes it as well as the parts. */
    openpath_ref_t ref;
    if (!openpath_scan(o->path, strlen(o->path), 0, &ref) ||
        !openpath_resolve(ref.path, dirs.dirs, dirs.n, o->resolved,
                          sizeof o->resolved))
      return false;
    if (!line) {
      line = ref.line;
      col = ref.col;
    }
  }
  o->line = line;
  o->col = col;

  const char *editor =
      CFG.editor && *CFG.editor ? CFG.editor : getenv("EDITOR");
  char cmd[OPENPATH_MAX * 2 + 256];
  if (!openpath_command(CFG.open_command, editor, o->resolved, line, col, cmd,
                        sizeof cmd))
    return false;

  /* The editor starts where the file is: `:e other.c` in it means the file
   * beside this one, not one beside wherever the click happened. */
  char cwd[4096];
  struct stat st;
  snprintf(cwd, sizeof cwd, "%s", o->resolved);
  if (stat(cwd, &st) != 0 || !S_ISDIR(st.st_mode)) {
    char *slash = strrchr(cwd, '/');
    if (slash && slash != cwd)
      *slash = 0;
    else if (slash)
      slash[1] = 0;
    else
      live_cwd(leaf->pane, cwd, sizeof cwd);
  }

  const char *argv[] = {SLOSH_SHELL_DEFAULT, SLOSH_SHELL_CFLAG, cmd, NULL};
  const char *slash = strrchr(o->resolved, '/');
  node_t *fresh =
      open_place(a, leaf, argv, cwd, cmd,
                 slash && slash[1] ? slash + 1 : o->resolved, o->focus);
  if (!fresh) return false;
  pane_set_ephemeral(fresh->pane, true);
  o->out_id = fresh->id;
  return true;
}

/* What is openable at a pane-local cell. An OSC 8 `file://` link wins -- the
 * program said exactly what it meant -- and any other link is left alone;
 * then the text. Resolved here, not at the click, so a hover can only ever
 * advertise what a click would actually open.
 *
 * The cells it covers come along for the underline: for a link, the run of
 * cells on that row carrying the same URI; for text, every cell whose bytes
 * fall inside what the scanner matched, across the rows a wrap spread it
 * over. */
bool app_path_at(app_t *a, node_t *n, uint16_t x, uint16_t y,
                 open_hover_t *out) {
  memset(out, 0, sizeof *out);
  if (!n || n->kind != NODE_LEAF || !n->pane) return false;
  pane_t *p = n->pane;
  open_dirs_t dirs;

  char uri[OPENPATH_MAX];
  openpath_ref_t ref;
  if (pane_link_at(p, x, y, uri, sizeof uri)) {
    char host[256] = "";
#ifndef _WIN32
    if (gethostname(host, sizeof host) != 0) host[0] = 0;
    host[sizeof host - 1] = 0;
#endif
    if (!openpath_from_uri(uri, strlen(uri), host, &ref)) return false;
    open_dirs(p, &dirs);
    if (!openpath_resolve(ref.path, dirs.dirs, dirs.n, out->path,
                          sizeof out->path))
      return false;
    char other[OPENPATH_MAX];
    uint16_t x0 = x, x1 = x, w = pane_cols(p);
    while (x0 > 0 &&
           pane_link_at(p, (uint16_t)(x0 - 1), y, other, sizeof other) &&
           strcmp(other, uri) == 0)
      x0--;
    while (x1 + 1 < w &&
           pane_link_at(p, (uint16_t)(x1 + 1), y, other, sizeof other) &&
           strcmp(other, uri) == 0)
      x1++;
    out->runs[0].row = y;
    out->runs[0].x0 = x0;
    out->runs[0].x1 = x1;
    out->nruns = 1;
  } else {
    uint16_t cols = pane_cols(p);
    size_t noffs = (size_t)cols * OPEN_HOVER_RUNS;
    uint32_t *offs = noffs ? calloc(noffs, sizeof *offs) : NULL;
    char text[OPENPATH_MAX * 2];
    size_t len = 0, at = 0;
    uint16_t top = 0, nrows = 0;
    bool ok = offs &&
              pane_line_map(p, x, y, text, sizeof text, &len, &at, offs, noffs,
                            &top, &nrows) &&
              openpath_scan(text, len, at, &ref);
    if (ok) {
      open_dirs(p, &dirs);
      ok = openpath_resolve(ref.path, dirs.dirs, dirs.n, out->path,
                            sizeof out->path);
    }
    if (ok) {
      /* Cells are in text order, so a run is a stretch of consecutive
       * cells inside the span; one per row is all a wrap can make. */
      for (uint16_t r = 0; r < nrows && r < OPEN_HOVER_RUNS; r++) {
        int x0 = -1, x1 = -1;
        for (uint16_t c = 0; c < cols; c++) {
          uint32_t o = offs[(size_t)r * cols + c];
          if (o >= ref.start && o < ref.end) {
            if (x0 < 0) x0 = c;
            x1 = c;
          }
        }
        if (x0 >= 0 && out->nruns < OPEN_HOVER_RUNS) {
          out->runs[out->nruns].row = (uint16_t)(top + r);
          out->runs[out->nruns].x0 = (uint16_t)x0;
          out->runs[out->nruns].x1 = (uint16_t)x1;
          out->nruns++;
        }
      }
    }
    free(offs);
    if (!ok) return false;
  }
  (void)a;
  out->on = true;
  out->pane = n->id;
  out->mx = x;
  out->my = y;
  out->line = ref.line;
  out->col = ref.col;
  return true;
}

/* A click at a pane-local cell, asking to open what is under it. False when
 * there is nothing there that exists on this machine, and the click is the
 * caller's to use as an ordinary click. */
bool app_open_at(app_t *a, node_t *n, uint16_t x, uint16_t y) {
  open_hover_t h;
  if (!app_path_at(a, n, x, y, &h)) return false;
  open_path_t o = {.from = n->id, .focus = true};
  o.path = h.path;
  o.line = h.line;
  o.col = h.col;
  a->hover_path.on = false; /* what it pointed at is open now */
  return app_open_path(a, &o);
}

/* The modifier set a left click needs to open a path in this pane. */
static uint16_t open_mods_for(const node_t *n) {
  uint16_t m = CFG.open_mods;
  if (m && n && n->pane && pane_wants_mouse(n->pane)) m |= MOD_SHIFT;
  return m;
}

bool app_open_mods_match(const node_t *n, uint16_t mods) {
  uint16_t want = open_mods_for(n);
  return want && (mods & (MOD_SHIFT | MOD_CTRL | MOD_ALT)) == want;
}

void app_hover_path_update(app_t *a, const input_event_t *ev,
                           const char *action) {
  open_hover_t *h = &a->hover_path;
  if (!CFG.open_hover || !CFG.open_mods) {
    h->on = false;
    return;
  }
  node_t *n = NULL;
  if (action && strncmp(action, "pane:", 5) == 0)
    n = pane_by_id(a, (uint32_t)strtoul(action + 5, NULL, 10));
  /* Motion only: a press is about to do something (open it, or start a
   * selection), and a release or a wheel is not a pointer arriving. */
  if (!n || ev->maction != MOUSE_MOTION || !app_open_mods_match(n, ev->mods) ||
      ev->mx < n->content.x || ev->my < n->content.y) {
    if (ev->maction == MOUSE_MOTION || ev->maction == MOUSE_PRESS)
      h->on = false;
    return;
  }
  uint16_t x = (uint16_t)(ev->mx - n->content.x);
  uint16_t y = (uint16_t)(ev->my - n->content.y);
  app_path_at(a, n, x, y, h);
}

bool app_rerun_pane(app_t *a, uint32_t id) {
  node_t *n = id ? pane_by_id(a, id) : (a->ntabs ? cur(a)->focus : NULL);
  if (!n) return false;
  size_t ti = tab_of(a, n);
  if (ti == (size_t)-1) return false;
  bool ok =
      pane_suspended(n->pane) ? pane_start(n->pane) : pane_restart(n->pane);
  if (!ok) {
    app_toast(a, "cannot run it again");
    return false;
  }
  /* The new pty is born at the pane's current size: a dead pane is still laid
   * out and still resized, pane_resize() just had no pty to tell. Focus belongs
   * to the pane's tab, not whichever tab happens to be on screen: pointing the
   * current tab's focus at a background pane sent keys there and showed its
   * title beside the *current* tab's name. It could even dangle if that pane
   * then closed. */
  a->tabs[ti].focus = n;
  return true;
}

uint32_t app_focused_pane_id(app_t *a) {
  return a->ntabs && cur(a)->focus ? cur(a)->focus->id : 0;
}

uint32_t app_current_tab_id(app_t *a) { return a->ntabs ? cur(a)->id : 0; }

/* ---- resizing and reordering -------------------------------------------- */

static size_t index_in_parent(node_t *n) {
  for (size_t i = 0; i < n->parent->nkids; i++)
    if (n->parent->kids[i] == n) return i;
  return 0;
}

/* Move weight between two adjacent siblings, refusing to squeeze either out. */
/* `from` always shrinks. It stops at the floor rather than being pushed under
 * one: a pane below the floor collapses the whole tab into a list, and having
 * that happen because you nudged a divider one cell too far would read as the
 * session falling over rather than as a limit being reached. Every other
 * resizable thing simply stops, so this does too.
 *
 * The clamp lives here because both ways of resizing end up here — the mouse
 * through drag_edge and the keyboard through resize_focus — and a limit that
 * only one of them respected would be worse than none. */
void transfer_weight(node_t *from, node_t *to, int amount) {
  long min_weight = WEIGHT_MIN;

  node_t *sp = from->parent;
  if (sp && sp->nkids >= 2) {
    uint16_t floor_ = sp->dir == SPLIT_COLS ? MIN_PANE_COLS : MIN_PANE_ROWS;
    uint16_t gap = eff_gap(sp->dir);
    uint16_t span = sp->dir == SPLIT_COLS ? sp->rect.w : sp->rect.h;
    uint16_t gaps = (uint16_t)(gap * (sp->nkids - 1));
    uint16_t avail = span > gaps ? (uint16_t)(span - gaps) : span;
    long total = 0;
    for (size_t k = 0; k < sp->nkids; k++) total += sp->kids[k]->weight;
    /* Rounded up: the weight that buys exactly `floor_` cells is a fraction,
     * and rounding down buys one cell fewer — which is the cell that puts the
     * pane under the floor. */
    if (avail && total > 0) {
      long need = ((long)floor_ * total + avail - 1) / avail;
      if (need > min_weight) min_weight = need;
    }
  }

  if (from->weight - amount < min_weight)
    amount = (int)(from->weight - min_weight);
  if (amount <= 0) return; /* already at the floor: the nudge does nothing */
  from->weight -= amount;
  to->weight += amount;
}

/* Move the boundary next to the focused pane in the given direction. The pane
 * left of a boundary grows when it moves right — which is what a person means
 * by "wider", whichever side of it they are on. */
void resize_focus(app_t *a, int dx, int dy) {
  node_t *n = cur(a)->focus;
  if (!n) return;
  split_dir_t want = dx ? SPLIT_COLS : SPLIT_ROWS;
  while (n->parent && !(n->parent->dir == want && n->parent->nkids >= 2))
    n = n->parent;
  if (!n->parent) return; /* nothing to resize against, in that direction */

  node_t *p = n->parent;
  size_t i = index_in_parent(n);
  int dir = dx ? dx : dy;

  if (i + 1 < p->nkids) {
    if (dir > 0)
      transfer_weight(p->kids[i + 1], n, WEIGHT_STEP);
    else
      transfer_weight(n, p->kids[i + 1], WEIGHT_STEP);
  } else if (i > 0) {
    if (dir > 0)
      transfer_weight(n, p->kids[i - 1], WEIGHT_STEP);
    else
      transfer_weight(p->kids[i - 1], n, WEIGHT_STEP);
  }
  layout(a);
}

/* ---- equalising ---------------------------------------------------------
 *
 * Every visible pane an even share of the rows and columns it competes for.
 *
 * A split's children are weighted by *how many visible panes are behind each
 * of them*, not given a weight each: one pane beside a column of three is a
 * quarter of the width, not half of it. Weighting per child instead would make
 * "even" mean something different at every depth — the pane on its own would
 * get as much room as the three sharing the other side, which is the layout a
 * person asks for this action to get *away* from.
 *
 * Exactly equal cell counts are not something a tree can always express: a
 * nested split pays for its own gaps out of its share, and a share that is not
 * a whole number of cells lands where the layout's remainder loop puts it. So
 * this is the even division the tree *can* express, which is why the action is
 * "give every pane an even share" and not "make every pane the same size".
 *
 * Minimised panes are not counted. They are out of the layout entirely and
 * cost a row in the strip rather than a share of the tree, so counting one
 * would hand its share to a pane nobody can see. Their own weight is still
 * evened, because that is the share they come back to.
 *
 * Returns the number of visible panes under `n`. */
static size_t equalize_node(node_t *n) {
  if (n->kind == NODE_LEAF) {
    n->weight = WEIGHT_UNIT;
    /* A float is out of the layout like a minimised pane: counting one would
     * hand its share to a pane the tree is not showing. Its own weight is
     * still evened, because that is the share it lands back into. */
    return n->minimized || n->floating ? 0 : 1;
  }
  size_t vis = 0;
  for (size_t i = 0; i < n->nkids; i++) vis += equalize_node(n->kids[i]);
  /* A subtree with nothing visible in it is not laid out at all, so its weight
   * is never divided by — but it must not be zero either, or restoring the
   * pane inside it would give it no share to come back to. */
  n->weight = (int)(WEIGHT_UNIT * (vis ? vis : 1));
  return vis;
}

/* The current tab, like zooming and minimising: this is about the arrangement
 * you are looking at. False when there are no boundaries to move, so the
 * caller can say so rather than leaving a keystroke looking broken. */
bool app_equalize_splits(app_t *a) {
  node_t *root = cur(a)->root;
  if (!root || root->kind == NODE_LEAF) return false;
  equalize_node(root);
  layout(a);
  return true;
}

/* ---- rotating -----------------------------------------------------------
 *
 * A quarter turn clockwise, of the whole tab.
 *
 * Every split changes axis, and one of the two directions also reverses its
 * children — because that is what a quarter turn does to a stack. Turn a column
 * of panes clockwise and the one that was on top is now the one on the *right*,
 * so a row split becomes a column split read backwards; turn a row of them and
 * the leftmost becomes the top, so the order stands. Getting that asymmetry
 * wrong gives you a mirror image, which looks almost right and is not a
 * rotation: four turns would not come back.
 *
 * Four turns *do* come back, exactly, which is what makes this safe to press:
 * it is a permutation of the tree and nothing else. Weights travel with the
 * children they belong to, so a pane that had two thirds of the width has two
 * thirds of the height afterwards.
 *
 * Depth first, so a subtree is turned before the split above it reorders it —
 * the two operations are independent, but doing the children first keeps the
 * reversal reading as one thing rather than as something that has to be
 * reasoned about twice. */
static void rotate_node(node_t *n) {
  if (!n || n->kind == NODE_LEAF) return;
  for (size_t i = 0; i < n->nkids; i++) rotate_node(n->kids[i]);

  if (n->dir == SPLIT_ROWS) {
    for (size_t i = 0, j = n->nkids ? n->nkids - 1 : 0; i < j; i++, j--) {
      node_t *t = n->kids[i];
      n->kids[i] = n->kids[j];
      n->kids[j] = t;
    }
    n->dir = SPLIT_COLS;
  } else {
    n->dir = SPLIT_ROWS;
  }
}

/* The current tab, like zooming and equalising. False when there is nothing to
 * turn — one pane looks the same from every angle — and false when the turn
 * would not fit, which is the interesting case.
 *
 * A pane's share of one axis is not a share the other axis can always afford:
 * two rows split 19:6 are fine as rows and put the smaller one under the column
 * floor as columns, and a node that cannot give its children their floor takes
 * the *whole tab* down to a list (D6). So the turn is tried, the layout is asked
 * what it made of it, and a turn that flattened the tab is put back — the same
 * rule `split_fits` applies to splitting, and for the same reason: an action a
 * person just asked for should not be the thing that breaks the arrangement.
 *
 * Put back by turning three more times rather than by a second, mirrored
 * rotation. Four turns are the identity, so this *is* the inverse, and the
 * asymmetry between the two directions — the part that is easy to get wrong —
 * stays written down exactly once.
 *
 * A tab that was *already* a list is turned anyway: there is nothing to break,
 * and refusing would mean a window too small to lay out could never be turned
 * back into one that is. */
bool app_rotate_layout(app_t *a) {
  node_t *root = cur(a)->root;
  if (!root || root->kind == NODE_LEAF) return false;

  bool was_flat = a->flattened;
  rotate_node(root);
  layout(a);
  if (a->flattened && !was_flat) {
    rotate_node(root);
    rotate_node(root);
    rotate_node(root);
    layout(a);
    return false;
  }
  return true;
}

/* Turning because a person just asked for it, which is the only case that needs
 * telling why nothing happened. The two refusals are different facts and get
 * different words: one pane has no arrangement to turn, and a turn that would
 * flatten the tab was put back. Same split of responsibility as
 * `split_focus_ui`: the tree edit is quiet and the UI explains itself. */
void rotate_layout_ui(app_t *a) {
  bool one_pane = cur(a)->root && cur(a)->root->kind == NODE_LEAF;
  if (!app_rotate_layout(a))
    app_toast(a, one_pane ? "nothing to turn" : "no room to turn it");
}

/* Land a dragged pane beside the target, on the side its drop zone named:
 * the same detach-and-place surgery moving a pane to another tab does,
 * aimed within the tab. A flat join through place_beside, exactly like a
 * border-click split — three drops into a row are three even columns, not a
 * bisection cascade — and `0` evens the shares as ever. Both panes must be
 * in the same tab, which is the only place a drop zone can be painted: only
 * the current tab is composed. */
bool insert_pane_beside(app_t *a, uint32_t src_id, uint32_t dst_id, char side) {
  node_t *src = pane_by_id(a, src_id), *dst = pane_by_id(a, dst_id);
  if (!src || !dst || src == dst || dst->floating) return false;
  size_t ti = tab_of(a, src);
  if (ti == (size_t)-1 || tab_of(a, dst) != ti) return false;

  size_t from;
  bool emptied = false;
  if (!detach_leaf(a, src, &from, &emptied)) return false;
  /* Two leaves in one tree share a root split, so detaching one cannot
   * empty the tab; the guard is here for the day that stops being true. */
  if (emptied) return false;
  place_beside(a, &a->tabs[ti], dst, src, side_dir(side),
               side == 'l' || side == 't');
  a->tabs[ti].focus = src; /* your hand was on it; it keeps the keyboard */
  layout(a);
  return true;
}

/* Reordering is a swap of two leaves, in place: their positions, weights and
 * parents trade, and everything else about them is untouched. */
bool swap_panes(app_t *a, uint32_t id_a, uint32_t id_b) {
  if (id_a == id_b) return false;
  node_t *x = pane_by_id(a, id_a), *y = pane_by_id(a, id_b);
  if (!x || !y || !x->parent || !y->parent) return false;

  node_t *px = x->parent, *py = y->parent;
  size_t ix = index_in_parent(x), iy = index_in_parent(y);
  int wx = x->weight, wy = y->weight;

  px->kids[ix] = y;
  py->kids[iy] = x;
  y->parent = px;
  x->parent = py;
  y->weight = wx;
  x->weight = wy;
  layout(a);
  return true;
}

/* ---- focus -------------------------------------------------------------- */

struct dirsearch {
  node_t *from;
  int dx, dy;
  node_t *best;
  long best_score;
};

static void dir_cb(node_t *n, void *ud) {
  struct dirsearch *d = ud;
  if (n == d->from) return;
  /* centres, in a coordinate space where a row counts double so that
   * "nearest" means the same thing horizontally and vertically */
  long fx = d->from->rect.x * 2 + d->from->rect.w,
       fy = d->from->rect.y * 2 + d->from->rect.h;
  long nx = n->rect.x * 2 + n->rect.w, ny = n->rect.y * 2 + n->rect.h;
  long along = d->dx ? (nx - fx) * d->dx : (ny - fy) * d->dy;
  if (along <= 0) return; /* not in that direction */
  long across = d->dx ? labs(ny - fy) : labs(nx - fx);
  long score = along + across * 4; /* prefer straight ahead over diagonal */
  if (!d->best || score < d->best_score) {
    d->best = n;
    d->best_score = score;
  }
}

void focus_dir(app_t *a, int dx, int dy) {
  if (!cur(a)->focus) return;
  struct dirsearch d = {cur(a)->focus, dx, dy, NULL, 0};
  walk(cur(a)->root, dir_cb, &d);
  if (d.best) cur(a)->focus = d.best;
}

struct nextsearch {
  node_t *from;
  node_t *first, *prev_match, *next;
  bool seen;
};
static void next_cb(node_t *n, void *ud) {
  struct nextsearch *s = ud;
  if (!s->first) s->first = n;
  if (s->seen && !s->next) s->next = n;
  if (n == s->from) s->seen = true;
}

void focus_next(app_t *a) {
  struct nextsearch s = {cur(a)->focus, NULL, NULL, NULL, false};
  walk(cur(a)->root, next_cb, &s);
  cur(a)->focus = s.next ? s.next : s.first;
}
