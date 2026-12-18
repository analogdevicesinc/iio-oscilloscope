/**
 * Copyright (C) 2026 Analog Devices, Inc.
 *
 * Licensed under the GPL-2.
 *
 * ADRV9104 plugin. The device is a single IIO device ("adrv9104") that holds the RX1, RX2 and TX1
 * controls, the three LOs, the TX DDS and the RX/TX buffers. Only one RX channel is usable at a
 * time (it depends on the loaded profile). Channels that are not part of the profile report
 * -ENODEV, in which case their section is shown insensitive.
 **/
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <glib.h>
#include <gtk/gtk.h>
#include <iio/iio.h>

#include "../osc.h"
#include "../osc_plugin.h"
#include "../config.h"
#include "dac_data_manager.h"

#define THIS_DRIVER	"ADRV9104"
#define DEV_NAME	"adrv9104"

#define MAX_ROWS	24
#define NUM_RX		2
#define REFRESH_MS	1000

enum field_kind {
	FIELD_COMBO,	/* string attribute with an *_available list */
	FIELD_SPIN,	/* numeric attribute, shown as value / scale */
	FIELD_CHECK,	/* boolean attribute */
	FIELD_LABEL,	/* read only attribute */
};

struct field {
	const char *label;
	/* channel id. A %d is replaced with the section index */
	const char *chn_id;
	bool output;
	const char *attr;
	enum field_kind kind;
	double min;
	double max;
	double step;
	double scale;
	const char *unit;
	/* refreshed periodically (e.g. rssi) */
	bool live;
};

struct section;

struct row {
	const struct field *f;
	struct section *sec;
	struct iio_channel *chn;
	const struct iio_attr *attr;
	GtkWidget *widget;
};

struct section {
	char title[16];
	GtkWidget *frame;
	GtkWidget *status;
	struct row rows[MAX_ROWS];
	unsigned int n_rows;
	/* attribute used to find out whether the channel is part of the loaded profile */
	const struct iio_attr *probe;
	bool active;
};

struct plugin_private {
	struct iio_context *ctx;
	struct iio_device *dev;
	struct dac_data_manager *dac_manager;
	GtkWidget *notebook;
	GtkWidget *panel;
	struct section rx[NUM_RX];
	struct section tx;
	guint timer;
	bool updating;
	bool visible;
};

static struct plugin_private priv;

#define COMBO(_l, _c, _o, _a) \
	{ .label = _l, .chn_id = _c, .output = _o, .attr = _a, .kind = FIELD_COMBO }
#define CHECK(_l, _c, _o, _a) \
	{ .label = _l, .chn_id = _c, .output = _o, .attr = _a, .kind = FIELD_CHECK }
#define SPIN(_l, _c, _o, _a, _min, _max, _step, _scale) \
	{ .label = _l, .chn_id = _c, .output = _o, .attr = _a, .kind = FIELD_SPIN, \
	  .min = _min, .max = _max, .step = _step, .scale = _scale }
#define LABEL(_l, _c, _o, _a, _scale, _unit, _live) \
	{ .label = _l, .chn_id = _c, .output = _o, .attr = _a, .kind = FIELD_LABEL, \
	  .scale = _scale, .unit = _unit, .live = _live }

static const struct field rx_fields[] = {
	COMBO("ENSM mode", "voltage%d", false, "ensm_mode"),
	COMBO("Gain control mode", "voltage%d", false, "gain_control_mode"),
	SPIN("Hardware gain (dB)", "voltage%d", false, "hardwaregain", -50, 100, 0.5, 1),
	COMBO("Digital gain control", "voltage%d", false, "digital_gain_control_mode"),
	COMBO("Port enable mode", "voltage%d", false, "port_en_mode"),
	SPIN("LO frequency (MHz)", "altvoltage%d", false, "frequency", 30, 6000, 0.001, 1e6),
	LABEL("Sampling rate (MSPS)", "voltage%d", false, "sampling_frequency", 1e6, "MSPS", false),
	LABEL("RF bandwidth (MHz)", "voltage%d", false, "bandwidth", 1e6, "MHz", false),
	LABEL("RSSI (dB)", "voltage%d", false, "rssi", 1, "dB", true),
	CHECK("Track RF DC", "voltage%d", false, "track_rf_dc_en"),
	CHECK("Track RSSI", "voltage%d", false, "track_rssi_en"),
	CHECK("Track quadrature (FIC)", "voltage%d", false, "track_quadrature_err_fic_en"),
	CHECK("Track quadrature (WPOLY)", "voltage%d", false, "track_quadrature_err_wpoly_en"),
	CHECK("Track gain control detect", "voltage%d", false, "track_gain_ctl_detect_en"),
	CHECK("Track baseband DC reject", "voltage%d", false, "track_baseband_dc_reject_en"),
	CHECK("Track harmonic distortion", "voltage%d", false, "track_harmonic_distortion_en"),
};

static const struct field tx_fields[] = {
	COMBO("ENSM mode", "voltage%d", true, "ensm_mode"),
	COMBO("Attenuation control mode", "voltage%d", true, "atten_control_mode"),
	SPIN("Hardware gain (dB)", "voltage%d", true, "hardwaregain", -50, 0, 0.05, 1),
	COMBO("Port enable mode", "voltage%d", true, "port_en_mode"),
	SPIN("LO frequency (MHz)", "altvoltage%d", true, "frequency", 30, 6000, 0.001, 1e6),
	LABEL("Sampling rate (MSPS)", "voltage%d", true, "sampling_frequency", 1e6, "MSPS", false),
	LABEL("RF bandwidth (MHz)", "voltage%d", true, "bandwidth_hz", 1e6, "MHz", false),
};

static void refresh_row(struct row *row);
static void refresh_section(struct section *sec, bool live_only);

static ssize_t read_attr_str(const struct iio_attr *attr, char *buf, size_t len)
{
	ssize_t ret = iio_attr_read_raw(attr, buf, len - 1);

	if (ret < 0)
		return ret;

	buf[ret] = '\0';
	g_strchomp(buf);

	return ret;
}

static void fill_combo(struct row *row)
{
	const struct iio_attr *avail;
	char name[96], buf[256];
	char **opts;
	int i;

	snprintf(name, sizeof(name), "%s_available", row->f->attr);
	avail = iio_channel_find_attr(row->chn, name);
	if (!avail || read_attr_str(avail, buf, sizeof(buf)) < 0)
		return;

	opts = g_strsplit(buf, " ", -1);
	for (i = 0; opts[i]; i++)
		if (opts[i][0])
			gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(row->widget), opts[i]);
	g_strfreev(opts);
}

static void save_row(GtkWidget *widget, struct row *row)
{
	int ret = 0;

	if (priv.updating)
		return;

	switch (row->f->kind) {
	case FIELD_COMBO: {
		gchar *txt = gtk_combo_box_text_get_active_text(GTK_COMBO_BOX_TEXT(row->widget));

		if (!txt)
			return;
		ret = iio_attr_write_string(row->attr, txt);
		g_free(txt);
		break;
	}
	case FIELD_SPIN: {
		double val = gtk_spin_button_get_value(GTK_SPIN_BUTTON(row->widget));

		/* integer valued attributes are expressed in Hz, the double ones (gain) in dB */
		if (row->f->scale > 1)
			ret = iio_attr_write_longlong(row->attr,
						      (long long)(val * row->f->scale + 0.5));
		else
			ret = iio_attr_write_double(row->attr, val);
		break;
	}
	case FIELD_CHECK:
		ret = iio_attr_write_bool(row->attr,
					  gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(row->widget)));
		break;
	default:
		return;
	}

	if (ret < 0)
		fprintf(stderr, THIS_DRIVER ": failed to write %s: %d\n", row->f->attr, ret);

	/* Other attributes might have changed (e.g. ENSM, profile dependent ranges) */
	refresh_section(row->sec, false);
}

static void refresh_row(struct row *row)
{
	const struct field *f = row->f;
	char buf[256];
	long long ll;
	double d;
	bool b;
	int ret;

	priv.updating = true;

	switch (f->kind) {
	case FIELD_COMBO:
		if (read_attr_str(row->attr, buf, sizeof(buf)) < 0)
			break;
		gtk_combo_box_set_active(GTK_COMBO_BOX(row->widget), -1);
		{
			GtkTreeModel *model = gtk_combo_box_get_model(GTK_COMBO_BOX(row->widget));
			GtkTreeIter it;
			int idx = 0;
			bool ok = gtk_tree_model_get_iter_first(model, &it);

			while (ok) {
				gchar *txt;

				gtk_tree_model_get(model, &it, 0, &txt, -1);
				if (!strcmp(txt, buf))
					gtk_combo_box_set_active(GTK_COMBO_BOX(row->widget), idx);
				g_free(txt);
				idx++;
				ok = gtk_tree_model_iter_next(model, &it);
			}
		}
		break;
	case FIELD_SPIN:
		if (f->scale > 1) {
			ret = iio_attr_read_longlong(row->attr, &ll);
			d = (double)ll / f->scale;
		} else {
			ret = iio_attr_read_double(row->attr, &d);
		}
		if (!ret)
			gtk_spin_button_set_value(GTK_SPIN_BUTTON(row->widget), d);
		break;
	case FIELD_CHECK:
		if (!iio_attr_read_bool(row->attr, &b))
			gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(row->widget), b);
		break;
	case FIELD_LABEL:
		if (f->scale > 1) {
			if (iio_attr_read_longlong(row->attr, &ll))
				break;
			d = (double)ll / f->scale;
		} else if (iio_attr_read_double(row->attr, &d)) {
			break;
		}
		snprintf(buf, sizeof(buf), "%.3f %s", d, f->unit ?: "");
		gtk_label_set_text(GTK_LABEL(row->widget), buf);
		break;
	}

	priv.updating = false;
}

static void refresh_section(struct section *sec, bool live_only)
{
	char buf[64];
	unsigned int i;

	/* the channel is part of the profile only if its attributes can be read */
	sec->active = sec->probe && read_attr_str(sec->probe, buf, sizeof(buf)) >= 0;
	gtk_widget_set_sensitive(sec->frame, sec->active);
	gtk_label_set_text(GTK_LABEL(sec->status),
			   sec->active ? "" : "Not enabled in the loaded profile");
	if (!sec->active)
		return;

	for (i = 0; i < sec->n_rows; i++) {
		if (live_only && !sec->rows[i].f->live)
			continue;
		refresh_row(&sec->rows[i]);
	}
}

static void update_dds_range(void)
{
	const struct iio_attr *attr;
	struct iio_channel *chn;
	long long rate = 0;

	if (!priv.dac_manager)
		return;

	chn = iio_device_find_channel(priv.dev, "voltage0", true);
	attr = chn ? iio_channel_find_attr(chn, "sampling_frequency") : NULL;
	if (attr)
		iio_attr_read_longlong(attr, &rate);

	/* TX is not in the profile: nothing sensible to limit the tones to */
	dac_data_manager_freq_widgets_range_update(priv.dac_manager,
						   rate > 0 ? (double)rate : INT_MAX / 2.0);
	dac_data_manager_update_iio_widgets(priv.dac_manager);
}

static void refresh_all(void)
{
	unsigned int i;

	for (i = 0; i < NUM_RX; i++)
		refresh_section(&priv.rx[i], false);
	refresh_section(&priv.tx, false);
	update_dds_range();
}

static void reload_clicked(GtkButton *btn, gpointer data)
{
	refresh_all();
}

static gboolean refresh_timer(gpointer data)
{
	unsigned int i;

	if (!priv.visible)
		return G_SOURCE_CONTINUE;

	for (i = 0; i < NUM_RX; i++)
		refresh_section(&priv.rx[i], true);

	return G_SOURCE_CONTINUE;
}

static void build_section(struct section *sec, const char *title, int index,
			  const struct field *fields, unsigned int n_fields)
{
	GtkWidget *grid;
	unsigned int i, line = 1;

	snprintf(sec->title, sizeof(sec->title), "%s", title);
	sec->frame = gtk_frame_new(title);
	grid = gtk_grid_new();
	gtk_grid_set_row_spacing(GTK_GRID(grid), 4);
	gtk_grid_set_column_spacing(GTK_GRID(grid), 8);
	gtk_container_set_border_width(GTK_CONTAINER(grid), 6);
	gtk_container_add(GTK_CONTAINER(sec->frame), grid);

	sec->status = gtk_label_new("");
	gtk_grid_attach(GTK_GRID(grid), sec->status, 0, 0, 2, 1);

	for (i = 0; i < n_fields; i++) {
		const struct field *f = &fields[i];
		struct row *row = &sec->rows[sec->n_rows];
		GtkWidget *label;
		char id[32];

		snprintf(id, sizeof(id), f->chn_id, index);
		row->chn = iio_device_find_channel(priv.dev, id, f->output);
		row->attr = row->chn ? iio_channel_find_attr(row->chn, f->attr) : NULL;
		/* attributes may be missing on one of the RX channels */
		if (!row->attr)
			continue;

		row->f = f;
		row->sec = sec;

		switch (f->kind) {
		case FIELD_COMBO:
			row->widget = gtk_combo_box_text_new();
			fill_combo(row);
			g_signal_connect(row->widget, "changed", G_CALLBACK(save_row), row);
			break;
		case FIELD_SPIN:
			row->widget = gtk_spin_button_new_with_range(f->min, f->max, f->step);
			gtk_spin_button_set_digits(GTK_SPIN_BUTTON(row->widget),
						   f->scale > 1 ? 3 : 2);
			g_signal_connect(row->widget, "value-changed", G_CALLBACK(save_row), row);
			break;
		case FIELD_CHECK:
			row->widget = gtk_check_button_new();
			g_signal_connect(row->widget, "toggled", G_CALLBACK(save_row), row);
			break;
		case FIELD_LABEL:
			row->widget = gtk_label_new("-");
			gtk_widget_set_halign(row->widget, GTK_ALIGN_START);
			break;
		}

		label = gtk_label_new(f->label);
		gtk_widget_set_halign(label, GTK_ALIGN_START);
		gtk_grid_attach(GTK_GRID(grid), label, 0, line, 1, 1);
		gtk_grid_attach(GTK_GRID(grid), row->widget, 1, line, 1, 1);
		line++;

		if (!strcmp(f->attr, "ensm_mode"))
			sec->probe = row->attr;

		sec->n_rows++;
	}
}

static GtkWidget *adrv9104_init(struct osc_plugin *plugin, GtkWidget *notebook,
				const char *ini_fn)
{
	GtkWidget *box, *top, *sections, *reload, *dds_frame, *scroll;
	char title[16];
	unsigned int i;

	memset(&priv, 0, sizeof(priv));
	priv.ctx = osc_create_context();
	if (!priv.ctx)
		return NULL;

	priv.dev = iio_context_find_device(priv.ctx, DEV_NAME);
	if (!priv.dev) {
		osc_destroy_context(priv.ctx);
		priv.ctx = NULL;
		return NULL;
	}
	priv.notebook = notebook;

	box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
	gtk_container_set_border_width(GTK_CONTAINER(box), 8);

	top = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	reload = gtk_button_new_with_label("Reload settings");
	g_signal_connect(reload, "clicked", G_CALLBACK(reload_clicked), NULL);
	gtk_box_pack_start(GTK_BOX(top), reload, FALSE, FALSE, 0);
	gtk_box_pack_start(GTK_BOX(box), top, FALSE, FALSE, 0);

	sections = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	for (i = 0; i < NUM_RX; i++) {
		snprintf(title, sizeof(title), "RX%u", i + 1);
		build_section(&priv.rx[i], title, i, rx_fields, G_N_ELEMENTS(rx_fields));
		gtk_box_pack_start(GTK_BOX(sections), priv.rx[i].frame, TRUE, TRUE, 0);
	}
	build_section(&priv.tx, "TX1", 0, tx_fields, G_N_ELEMENTS(tx_fields));
	gtk_box_pack_start(GTK_BOX(sections), priv.tx.frame, TRUE, TRUE, 0);
	gtk_box_pack_start(GTK_BOX(box), sections, FALSE, FALSE, 0);

	priv.dac_manager = dac_data_manager_new(priv.dev, NULL, priv.ctx);
	if (priv.dac_manager) {
		dds_frame = gtk_frame_new("DDS / TX buffer");
		gtk_container_add(GTK_CONTAINER(dds_frame),
				  dac_data_manager_get_gui_container(priv.dac_manager));
		gtk_box_pack_start(GTK_BOX(box), dds_frame, TRUE, TRUE, 0);
		dac_data_manager_set_buffer_chooser_current_folder(priv.dac_manager,
								   OSC_WAVEFORM_FILE_PATH);
	} else {
		printf(THIS_DRIVER ": could not create the DDS manager, DDS tab disabled\n");
	}

	scroll = gtk_scrolled_window_new(NULL, NULL);
	gtk_container_add(GTK_CONTAINER(scroll), box);
	gtk_widget_show_all(scroll);
	priv.panel = scroll;

	refresh_all();
	priv.timer = g_timeout_add(REFRESH_MS, refresh_timer, NULL);

	return scroll;
}

static void update_active_page(struct osc_plugin *plugin, gint active_page, gboolean is_detached)
{
	priv.visible = is_detached ||
		active_page == gtk_notebook_page_num(GTK_NOTEBOOK(priv.notebook), priv.panel);

	if (priv.visible)
		refresh_all();
}

static void get_preferred_size(const struct osc_plugin *plugin, int *width, int *height)
{
	if (width)
		*width = 1000;
	if (height)
		*height = 700;
}

static void context_destroy(struct osc_plugin *plugin, const char *ini_fn)
{
	if (priv.timer)
		g_source_remove(priv.timer);
	if (priv.dac_manager)
		dac_data_manager_free(priv.dac_manager);
	if (priv.ctx)
		osc_destroy_context(priv.ctx);
	memset(&priv, 0, sizeof(priv));
}

static bool adrv9104_identify(const struct osc_plugin *plugin)
{
	/* Use the OSC's IIO context just to detect the devices */
	struct iio_context *osc_ctx = get_context_from_osc();

	return !!iio_context_find_device(osc_ctx, DEV_NAME);
}

/* Keep the generic "DAC Data Manager" plugin from creating a second DDS tab for this device */
static GSList *get_dac_dev_names(const struct osc_plugin *plugin)
{
	return g_slist_append(NULL, (gpointer)DEV_NAME);
}

struct osc_plugin plugin = {
	.name = THIS_DRIVER,
	.identify = adrv9104_identify,
	.init = adrv9104_init,
	.update_active_page = update_active_page,
	.get_preferred_size = get_preferred_size,
	.destroy = context_destroy,
	.get_dac_dev_names = get_dac_dev_names,
};
