#include "ui.h"
#include "ui_nav.h"
#include "theme.h"
#include "icons.h"
#include "scene_style.h"
#include "status_bar.h"
#include "rmaker_data.h"
#include "esp_log.h"
#include "bsp/m5stack_tab5.h"
#include "cJSON.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "ui_scenedetail";

static lv_obj_t *s_screen     = NULL;
static lv_obj_t *s_list       = NULL;
static char     *s_node_id    = NULL;
static char     *s_scene_id   = NULL;
static char     *s_scene_name = NULL;   // for the auto-resolution heuristic

/* Style row + modal state. The settings-style row at the bottom of the
 * param list shows a 48 px swatch reflecting the currently-resolved
 * (icon, colour). Tapping it opens a full-screen modal containing the
 * actual picker. The picker button refs are live only while the modal
 * exists; we clear them on close to avoid stale pointers. */
static lv_obj_t *s_style_swatch       = NULL;
static lv_obj_t *s_swatch_icon_label  = NULL;
static lv_obj_t *s_style_modal        = NULL;
static lv_obj_t *s_icon_auto_btn                                = NULL;
static lv_obj_t *s_icon_btns[SCENE_ICON_PRESET_COUNT]           = { NULL };
static lv_obj_t *s_color_auto_btn                               = NULL;
static lv_obj_t *s_color_btns[SCENE_COLOR_PRESET_COUNT]         = { NULL };

static void paint_swatch(void);

static void paint_picker(void)
{
    if (!s_node_id || !s_scene_id) return;
    scene_style_t cur = scene_style_get(s_node_id, s_scene_id);

    /* Icon row: highlight the matching button (or "Auto"). */
    for (int i = 0; i < SCENE_ICON_PRESET_COUNT; i++) {
        if (!s_icon_btns[i] || !lv_obj_is_valid(s_icon_btns[i])) continue;
        bool active = (cur.icon_idx == (uint8_t)i);
        lv_obj_set_style_border_color(s_icon_btns[i],
            active ? UI_COLOR_ACCENT : UI_COLOR_BORDER_DIM, 0);
        lv_obj_set_style_border_width(s_icon_btns[i], active ? 2 : 1, 0);
    }
    if (s_icon_auto_btn && lv_obj_is_valid(s_icon_auto_btn)) {
        bool active = (cur.icon_idx == SCENE_STYLE_AUTO);
        lv_obj_set_style_border_color(s_icon_auto_btn,
            active ? UI_COLOR_ACCENT : UI_COLOR_BORDER_DIM, 0);
        lv_obj_set_style_border_width(s_icon_auto_btn, active ? 2 : 1, 0);
    }

    /* Colour row: same idea. */
    for (int i = 0; i < SCENE_COLOR_PRESET_COUNT; i++) {
        if (!s_color_btns[i] || !lv_obj_is_valid(s_color_btns[i])) continue;
        bool active = (cur.color_idx == (uint8_t)i);
        lv_obj_set_style_border_color(s_color_btns[i],
            active ? UI_COLOR_TEXT : UI_COLOR_BORDER_DIM, 0);
        lv_obj_set_style_border_width(s_color_btns[i], active ? 3 : 1, 0);
    }
    if (s_color_auto_btn && lv_obj_is_valid(s_color_auto_btn)) {
        bool active = (cur.color_idx == SCENE_STYLE_AUTO);
        lv_obj_set_style_border_color(s_color_auto_btn,
            active ? UI_COLOR_ACCENT : UI_COLOR_BORDER_DIM, 0);
        lv_obj_set_style_border_width(s_color_auto_btn, active ? 2 : 1, 0);
    }

    /* Swatch lives outside the modal — repaint it too so the bottom-row
     * preview stays in sync as the user clicks presets. */
    paint_swatch();
}

static void paint_swatch(void)
{
    if (!s_style_swatch || !lv_obj_is_valid(s_style_swatch)) return;
    if (!s_node_id || !s_scene_id) return;
    const char *icon  = NULL;
    uint32_t    color = 0;
    scene_style_resolve(s_node_id, s_scene_id,
                        s_scene_name ? s_scene_name : "",
                        &icon, &color);
    lv_obj_set_style_bg_color(s_style_swatch, lv_color_hex(color), 0);
    if (s_swatch_icon_label && lv_obj_is_valid(s_swatch_icon_label) && icon) {
        lv_label_set_text(s_swatch_icon_label, icon);
    }
}

/* User_data for picker buttons encodes the index they represent.
 * 0..N-1 = preset index, 0xFF = "Auto" (clear that axis). */
static void on_icon_btn_clicked(lv_event_t *e)
{
    uint8_t idx = (uint8_t)(intptr_t)lv_event_get_user_data(e);
    scene_style_t cur = scene_style_get(s_node_id, s_scene_id);
    cur.icon_idx = idx;
    scene_style_set(s_node_id, s_scene_id, cur);
    paint_picker();
}

static void on_color_btn_clicked(lv_event_t *e)
{
    uint8_t idx = (uint8_t)(intptr_t)lv_event_get_user_data(e);
    scene_style_t cur = scene_style_get(s_node_id, s_scene_id);
    cur.color_idx = idx;
    scene_style_set(s_node_id, s_scene_id, cur);
    paint_picker();
}

static void on_screen_deleted(lv_event_t *e)
{
    (void)e;
    /* Modal lives on lv_layer_top — outside any screen. If the user
     * navigates back with it open, drop it explicitly so we don't leak
     * an overlay onto the next screen. */
    if (s_style_modal && lv_obj_is_valid(s_style_modal)) {
        lv_obj_delete_async(s_style_modal);
    }
    s_style_modal       = NULL;
    s_style_swatch      = NULL;
    s_swatch_icon_label = NULL;

    free(s_node_id);    s_node_id    = NULL;
    free(s_scene_id);   s_scene_id   = NULL;
    free(s_scene_name); s_scene_name = NULL;
    s_screen = NULL;
    s_list   = NULL;
    s_icon_auto_btn  = NULL;
    s_color_auto_btn = NULL;
    for (int i = 0; i < SCENE_ICON_PRESET_COUNT; i++)  s_icon_btns[i]  = NULL;
    for (int i = 0; i < SCENE_COLOR_PRESET_COUNT; i++) s_color_btns[i] = NULL;
}

static void on_back_clicked(lv_event_t *e)
{
    (void)e;
    ui_show_scenes();
}

/* Append an activate entry for one host into the open cJSON array. */
static void append_activate_entry(cJSON *arr, const char *node_id,
                                  const char *service, const char *param,
                                  const char *scene_id)
{
    cJSON *entry  = cJSON_CreateObject();
    cJSON *body   = cJSON_CreateObject();
    cJSON *svc    = cJSON_CreateObject();
    cJSON *action = cJSON_CreateArray();
    cJSON *step   = cJSON_CreateObject();
    cJSON_AddStringToObject(step, "id", scene_id);
    cJSON_AddStringToObject(step, "operation", "activate");
    cJSON_AddItemToArray(action, step);
    cJSON_AddItemToObject(svc, param, action);
    cJSON_AddItemToObject(body, service, svc);
    cJSON_AddStringToObject(entry, "node_id", node_id);
    cJSON_AddItemToObject(entry, "payload", body);
    cJSON_AddItemToArray(arr, entry);
}

/* Flush an array body to the worker queue and free the cJSON tree. */
static void flush_batch(cJSON **arrp, int *batches)
{
    if (!arrp || !*arrp) return;
    char *json = cJSON_PrintUnformatted(*arrp);
    cJSON_Delete(*arrp);
    *arrp = NULL;
    if (json) {
        rmaker_data_request_multi_set(json);
        free(json);
        if (batches) (*batches)++;
    }
}

static void on_activate_clicked(lv_event_t *e)
{
    (void)e;
    if (!s_scene_id) return;

    /* Walk every node hosting this scene_id, batching at most
     * RMAKER_DATA_MULTI_SET_MAX_PER_REQUEST entries per PUT. The
     * worker drains batches in FIFO order; cloud applies each batch
     * atomically per node within itself. */
    const size_t cap   = RMAKER_DATA_MULTI_SET_MAX_PER_REQUEST;
    cJSON       *batch = NULL;
    size_t       batch_count = 0;
    int          hosts        = 0;
    int          batches      = 0;

    rmaker_data_lock();
    size_t                count = 0;
    const rmaker_node_t  *nodes = rmaker_data_nodes(&count);
    for (size_t i = 0; i < count; i++) {
        const rmaker_node_t *n = &nodes[i];
        if (!n->scene_service || !n->scene_param) continue;
        for (size_t s = 0; s < n->scenes_count; s++) {
            if (!n->scenes[s].id || strcmp(n->scenes[s].id, s_scene_id) != 0) continue;
            if (!batch) {
                batch = cJSON_CreateArray();
                batch_count = 0;
                if (!batch) goto unlock;
            }
            append_activate_entry(batch, n->id, n->scene_service,
                                  n->scene_param, s_scene_id);
            hosts++;
            batch_count++;
            if (batch_count >= cap) {
                flush_batch(&batch, &batches);
            }
            break;
        }
    }
unlock:
    rmaker_data_unlock();

    /* Trailing partial batch. */
    flush_batch(&batch, &batches);

    if (hosts == 0) return;
    ESP_LOGI(TAG, "activate scene id=%s on %d node(s) in %d batch(es)",
             s_scene_id, hosts, batches);
}

static lv_obj_t *make_row(lv_obj_t *parent)
{
    lv_obj_t *row = lv_obj_create(parent);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, LV_PCT(100), 64);
    lv_obj_set_style_bg_color(row, UI_COLOR_SURFACE, 0);
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(row, 16, 0);
    lv_obj_set_style_pad_hor(row, 24, 0);
    lv_obj_set_style_pad_ver(row, 12, 0);
    lv_obj_set_style_pad_column(row, 16, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_CLICKABLE);
    return row;
}

static void render_value_row(lv_obj_t *parent, const char *name, const char *value)
{
    lv_obj_t *row = make_row(parent);

    lv_obj_t *l = lv_label_create(row);
    lv_label_set_text(l, name);
    lv_obj_set_width(l, 280);
    lv_obj_set_style_text_color(l, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(l, &lv_font_montserrat_24, 0);
    lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);

    lv_obj_t *v = lv_label_create(row);
    lv_label_set_text(v, value);
    lv_obj_set_flex_grow(v, 1);
    lv_obj_set_style_text_color(v, UI_COLOR_TEXT_DIM, 0);
    lv_obj_set_style_text_font(v, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_align(v, LV_TEXT_ALIGN_RIGHT, 0);
    lv_label_set_long_mode(v, LV_LABEL_LONG_DOT);
}

static void make_section_header(lv_obj_t *parent, const char *text)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_label_set_text(l, text);
    lv_obj_set_style_text_color(l, UI_COLOR_ACCENT, 0);
    lv_obj_set_style_text_font(l, &lv_font_montserrat_24, 0);
    lv_obj_set_style_pad_top(l, 12, 0);
    lv_obj_set_style_pad_bottom(l, 4, 0);
}

/* ---- Style picker -------------------------------------------------------
 * Two scrollable horizontal flex rows: one for icons (Auto + 12 presets),
 * one for colours (Auto + 10 swatches). Selection highlights immediately
 * and persists via scene_style_set(). */

static void style_btn_base(lv_obj_t *btn, int size)
{
    lv_obj_set_size(btn, size, size);
    lv_obj_set_style_radius(btn, 12, 0);
    lv_obj_set_style_bg_color(btn, UI_COLOR_SURFACE_HI, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(btn, 1, 0);
    lv_obj_set_style_border_color(btn, UI_COLOR_BORDER_DIM, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
}

static lv_obj_t *make_picker_row(lv_obj_t *parent)
{
    lv_obj_t *row = lv_obj_create(parent);
    lv_obj_remove_style_all(row);
    /* Wrap onto subsequent rows when buttons overflow — horizontal
     * scrolling here is hard to discover. Height auto-fits to whatever
     * the wrapped content needs. */
    lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, 10, 0);
    lv_obj_set_style_pad_row(row, 10, 0);
    return row;
}

static void render_style_picker(lv_obj_t *parent)
{
    make_section_header(parent, "Style - Icon");

    /* Icon row. */
    lv_obj_t *icon_row = make_picker_row(parent);

    /* Auto button: small "A" label, neutral colour. */
    s_icon_auto_btn = lv_button_create(icon_row);
    style_btn_base(s_icon_auto_btn, 60);
    lv_obj_add_event_cb(s_icon_auto_btn, on_icon_btn_clicked,
                        LV_EVENT_CLICKED, (void *)(intptr_t)SCENE_STYLE_AUTO);
    lv_obj_t *auto_lbl = lv_label_create(s_icon_auto_btn);
    lv_label_set_text(auto_lbl, "Auto");
    lv_obj_set_style_text_color(auto_lbl, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(auto_lbl, &lv_font_montserrat_20, 0);
    lv_obj_center(auto_lbl);

    /* Preset icons. */
    for (int i = 0; i < SCENE_ICON_PRESET_COUNT; i++) {
        lv_obj_t *btn = lv_button_create(icon_row);
        style_btn_base(btn, 60);
        lv_obj_add_event_cb(btn, on_icon_btn_clicked,
                            LV_EVENT_CLICKED, (void *)(intptr_t)i);
        lv_obj_t *lbl = lv_label_create(btn);
        lv_label_set_text(lbl, scene_icon_presets[i]);
        lv_obj_set_style_text_color(lbl, UI_COLOR_TEXT, 0);
        lv_obj_set_style_text_font(lbl, UI_ICON_FONT_M, 0);
        lv_obj_center(lbl);
        s_icon_btns[i] = btn;
    }

    make_section_header(parent, "Style - Colour");

    /* Colour row. */
    lv_obj_t *color_row = make_picker_row(parent);

    s_color_auto_btn = lv_button_create(color_row);
    style_btn_base(s_color_auto_btn, 56);
    lv_obj_add_event_cb(s_color_auto_btn, on_color_btn_clicked,
                        LV_EVENT_CLICKED, (void *)(intptr_t)SCENE_STYLE_AUTO);
    lv_obj_t *cauto_lbl = lv_label_create(s_color_auto_btn);
    lv_label_set_text(cauto_lbl, "Auto");
    lv_obj_set_style_text_color(cauto_lbl, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(cauto_lbl, &lv_font_montserrat_20, 0);
    lv_obj_center(cauto_lbl);

    for (int i = 0; i < SCENE_COLOR_PRESET_COUNT; i++) {
        lv_obj_t *btn = lv_button_create(color_row);
        style_btn_base(btn, 56);
        lv_obj_set_style_bg_color(btn, lv_color_hex(scene_color_presets[i]), 0);
        lv_obj_set_style_border_width(btn, 1, 0);
        lv_obj_add_event_cb(btn, on_color_btn_clicked,
                            LV_EVENT_CLICKED, (void *)(intptr_t)i);
        s_color_btns[i] = btn;
    }

    paint_picker();
}

/* ---- Style row + modal --------------------------------------------------
 * The bottom-of-list "Style" row shows a 48 px swatch with the currently
 * resolved (icon, colour). Tapping it opens a modal containing the picker
 * built by render_style_picker(). Modal is hosted on lv_layer_top so it
 * draws above the screen content with a dim backdrop. */

static void close_style_modal(void)
{
    if (!s_style_modal) return;
    lv_obj_delete_async(s_style_modal);
    s_style_modal = NULL;
    /* Picker DOM is going away — drop the refs so paint_picker doesn't
     * touch deleted buttons on the next click. */
    s_icon_auto_btn  = NULL;
    s_color_auto_btn = NULL;
    for (int i = 0; i < SCENE_ICON_PRESET_COUNT; i++)  s_icon_btns[i]  = NULL;
    for (int i = 0; i < SCENE_COLOR_PRESET_COUNT; i++) s_color_btns[i] = NULL;
}

static void on_modal_overlay_clicked(lv_event_t *e)
{
    /* Close only when the *overlay itself* was clicked — clicks bubbling
     * up from the card's children have a different target. */
    if (lv_event_get_target(e) == lv_event_get_current_target(e)) {
        close_style_modal();
    }
}

static void on_modal_done_clicked(lv_event_t *e)
{
    (void)e;
    close_style_modal();
}

static void open_style_modal(lv_event_t *e)
{
    (void)e;
    if (s_style_modal) return;

    lv_obj_t *ov = lv_obj_create(lv_layer_top());
    s_style_modal = ov;
    lv_obj_remove_style_all(ov);
    lv_obj_set_size(ov, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(ov, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(ov, LV_OPA_70, 0);
    lv_obj_remove_flag(ov, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(ov, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(ov, on_modal_overlay_clicked, LV_EVENT_CLICKED, NULL);

    lv_obj_t *card = lv_obj_create(ov);
    /* Height auto-fits the wrapped picker rows. */
    lv_obj_set_size(card, 1100, LV_SIZE_CONTENT);
    lv_obj_align(card, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_bg_color(card, UI_COLOR_SURFACE, 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(card, 24, 0);
    lv_obj_set_style_border_width(card, 0, 0);
    lv_obj_set_style_pad_all(card, 24, 0);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(card, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_row(card, 4, 0);

    /* Header row: title + Done button. */
    lv_obj_t *hdr = lv_obj_create(card);
    lv_obj_remove_style_all(hdr);
    lv_obj_set_size(hdr, LV_PCT(100), 56);
    lv_obj_set_flex_flow(hdr, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(hdr, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    lv_obj_t *htitle = lv_label_create(hdr);
    lv_label_set_text(htitle, "Style");
    lv_obj_set_style_text_color(htitle, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(htitle, &lv_font_montserrat_32, 0);
    lv_obj_set_flex_grow(htitle, 1);

    lv_obj_t *done = lv_button_create(hdr);
    ui_theme_style_back_btn(done);
    lv_obj_add_event_cb(done, on_modal_done_clicked, LV_EVENT_CLICKED, NULL);
    lv_obj_t *done_lbl = lv_label_create(done);
    lv_label_set_text(done_lbl, "Done");
    lv_obj_center(done_lbl);

    /* The actual two-row picker. */
    render_style_picker(card);
}

static void on_style_row_clicked(lv_event_t *e)
{
    open_style_modal(e);
}

static void render_style_row(lv_obj_t *parent)
{
    make_section_header(parent, "Appearance");

    lv_obj_t *row = make_row(parent);
    lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(row, on_style_row_clicked, LV_EVENT_CLICKED, NULL);

    lv_obj_t *l = lv_label_create(row);
    lv_label_set_text(l, "Style");
    lv_obj_set_style_text_color(l, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(l, &lv_font_montserrat_24, 0);
    lv_obj_set_flex_grow(l, 1);

    /* Swatch — rounded square showing resolved colour as fill and
     * resolved icon glyph in white on top. */
    lv_obj_t *sw = lv_obj_create(row);
    lv_obj_remove_style_all(sw);
    lv_obj_set_size(sw, 48, 48);
    lv_obj_set_style_radius(sw, 12, 0);
    lv_obj_set_style_bg_opa(sw, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(sw, 1, 0);
    lv_obj_set_style_border_color(sw, UI_COLOR_BORDER_DIM, 0);
    lv_obj_remove_flag(sw, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(sw, LV_OBJ_FLAG_CLICKABLE);   /* row handles click */
    s_style_swatch = sw;

    lv_obj_t *gl = lv_label_create(sw);
    lv_obj_set_style_text_color(gl, lv_color_white(), 0);
    lv_obj_set_style_text_font(gl, UI_ICON_FONT_M, 0);
    lv_obj_center(gl);
    s_swatch_icon_label = gl;

    paint_swatch();
}

static void render_from_cache(void)
{
    if (!s_list || !lv_obj_is_valid(s_list)) return;
    lv_obj_clean(s_list);

    /* Style first on the scene detail — the device list below is
     * mostly informational (who does this scene touch?), whereas the
     * Style swatch is the only actionable knob on this screen and so
     * deserves the prime spot. Mirror is intentionally opposite of
     * screen_device_detail, where the param controls are primary and
     * the style row is the long-tail customisation at the bottom. */
    render_style_row(s_list);

    make_section_header(s_list, "Devices");

    /* Walk every node hosting this scene_id and emit one row per
     * touched device. Same scene_id can live on multiple nodes (the
     * phone app authors them that way for cross-room scenes); we
     * surface all of them so the user can see the full reach. */
    rmaker_data_lock();
    size_t                count = 0;
    const rmaker_node_t  *nodes = rmaker_data_nodes(&count);
    size_t emitted = 0;
    for (size_t i = 0; i < count; i++) {
        const rmaker_node_t *n = &nodes[i];
        for (size_t s = 0; s < n->scenes_count; s++) {
            const rmaker_scene_t *sc = &n->scenes[s];
            if (!sc->id || strcmp(sc->id, s_scene_id) != 0) continue;
            for (size_t d = 0; d < sc->target_devices_count; d++) {
                const char *dev_key = sc->target_devices[d];
                if (!dev_key) continue;
                /* Resolve a friendly device name on this node. */
                const char *display = dev_key;
                for (size_t k = 0; k < n->devices_count; k++) {
                    if (n->devices[k].name && strcmp(n->devices[k].name, dev_key) == 0) {
                        display = n->devices[k].display_name ? n->devices[k].display_name : dev_key;
                        break;
                    }
                }
                /* Right-hand side: the node id, which uniquely identifies
                 * the physical box hosting the device. Same id the
                 * Settings → Network details / REPL `getnodeconfig`
                 * use, so it cross-references cleanly. */
                render_value_row(s_list, display, n->id ? n->id : "");
                emitted++;
            }
            break;   /* found scene on this node — move on */
        }
    }
    rmaker_data_unlock();

    if (emitted == 0) {
        lv_obj_t *p = lv_label_create(s_list);
        lv_label_set_text(p, "No targeted devices");
        lv_obj_set_style_text_color(p, UI_COLOR_TEXT_DIM, 0);
        lv_obj_set_style_text_font(p, &lv_font_montserrat_24, 0);
    }
}

void ui_show_scene_detail(const char *node_id, const char *scene_id)
{
    if (!node_id || !scene_id) return;

    bsp_display_lock(0);

    /* Pre-resolve the title text under the cache lock — the activate
     * handler walks the cache itself to fan out across every host, so
     * we no longer need to capture per-node scene_service / scene_param. */
    char title_text[64] = "Scene";
    rmaker_data_lock();
    size_t                count = 0;
    const rmaker_node_t  *nodes = rmaker_data_nodes(&count);
    for (size_t i = 0; i < count; i++) {
        if (strcmp(nodes[i].id, node_id) != 0) continue;
        for (size_t s = 0; s < nodes[i].scenes_count; s++) {
            if (strcmp(nodes[i].scenes[s].id, scene_id) == 0) {
                if (nodes[i].scenes[s].name) {
                    snprintf(title_text, sizeof(title_text), "%s",
                             nodes[i].scenes[s].name);
                }
                break;
            }
        }
        break;
    }
    rmaker_data_unlock();

    free(s_node_id);    s_node_id    = strdup(node_id);
    free(s_scene_id);   s_scene_id   = strdup(scene_id);
    free(s_scene_name); s_scene_name = strdup(title_text);

    s_screen = lv_obj_create(NULL);
    ui_theme_apply_root(s_screen);
    ui_theme_add_accent_strip(s_screen, lv_color_hex(0xE91E63));
    lv_obj_add_event_cb(s_screen, on_screen_deleted, LV_EVENT_DELETE, NULL);

    ui_status_bar_create(s_screen, "Scenes  >  Detail");

    lv_obj_t *back = ui_theme_make_back_btn(s_screen, on_back_clicked);
    lv_obj_align(back, LV_ALIGN_TOP_LEFT, 0, 80);

    lv_obj_t *act = lv_button_create(s_screen);
    ui_theme_style_back_btn(act);
    lv_obj_align(act, LV_ALIGN_TOP_RIGHT, 0, 80);
    lv_obj_add_event_cb(act, on_activate_clicked, LV_EVENT_CLICKED, NULL);
    lv_obj_t *act_lbl = lv_label_create(act);
    lv_label_set_text(act_lbl, "Activate");
    lv_obj_center(act_lbl);

    lv_obj_t *title = lv_label_create(s_screen);
    lv_label_set_text(title, title_text);
    lv_obj_set_style_text_color(title, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_48, 0);
    lv_obj_align(title, LV_ALIGN_TOP_LEFT, 200, 70);
    lv_label_set_long_mode(title, LV_LABEL_LONG_DOT);
    lv_obj_set_width(title, 700);

    s_list = lv_obj_create(s_screen);
    lv_obj_remove_style_all(s_list);
    lv_obj_set_size(s_list, LV_PCT(100), LV_PCT(70));
    lv_obj_align(s_list, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_flex_flow(s_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(s_list, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_row(s_list, 8, 0);
    lv_obj_set_scroll_dir(s_list, LV_DIR_VER);

    render_from_cache();

    ui_nav_load(s_screen);
    bsp_display_unlock();
}
