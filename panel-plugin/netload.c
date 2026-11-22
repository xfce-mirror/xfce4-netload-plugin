/*
 * Copyright 2003-2007 Bernhard Walle <bernhard@bwalle.de>
 * Copyright 2010 Florian Rivoal <frivoal@gmail.com>
 * -------------------------------------------------------------------------------------------------
 * 
 *  This program is free software; you can redistribute it and/or modify it
 *  under the terms of the GNU General Public License as published by the Free
 *  Software Foundation; either version 2 of the License, or (at your option)
 *  any later version.
 *
 * This program is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE.  See the GNU General Public License for
 * more details.
 *
 * You should have received a copy of the GNU General Public License along with
 * this program; if not, write to the Free Software Foundation, Inc., 675 Mass
 * Ave, Cambridge, MA 02139, USA.
 *
 * ------------------------------------------------------------------------------------------------- 
 */
#ifdef HAVE_XFCE_REVISION_H
#include "xfce-revision.h"
#endif

#include "net.h"
#include "utils.h"

#include <glib.h>
#include <gtk/gtk.h>

#include <libxfce4util/libxfce4util.h>
#include <libxfce4ui/libxfce4ui.h>
#include <libxfce4panel/libxfce4panel.h>

#include "monitor-label.h"


#define BORDER 8

/* Defaults */
#define DEFAULT_TEXT N_("Net")

#define INIT_MAX 4096
#define MINIMAL_MAX 1024
#define SHRINK_MAX 0.75

#define HISTSIZE_CALCULATE 4
#define HISTSIZE_STORE 20

static gchar* DEFAULT_COLOR[] = { "#FF4F00", "#FFE500" };

#define UPDATE_TIMEOUT 250
#define MAX_LENGTH 32

#define IN 0
#define OUT 1
#define TOT 2
#define SUM 2

/* Elements of the panel widget, sortable in the options dialog */
#define ELEMENT_TITLE 0
#define ELEMENT_IN 1
#define ELEMENT_BARS 2
#define ELEMENT_OUT 3
#define N_ELEMENTS 4

#define DEFAULT_ORDER "title,in,bars,out"

static const gchar *element_names[N_ELEMENTS] = { "title", "in", "bars", "out" };

#define APP_NAME N_("Xfce4-Netload-Plugin")

static char *errormessages[] = {
    N_("Unknown error."),
    N_("Linux proc device '/proc/net/dev' not found."),
    N_("Interface was not found.")
};

typedef struct
{
    gboolean use_label;
    gboolean show_bars;
    gboolean show_values;
    gboolean show_cumulative;
    gboolean values_as_bits;
    gboolean use_short_units;
    gboolean colorize_values;
    gboolean auto_max;
    gulong   max[SUM];
    gint     update_interval;
    gint     digits;
    GdkRGBA  color[SUM];
    gchar    *label_text;
    gchar    *network_device;
    gchar    *old_network_device;
    gint     order[N_ELEMENTS];
} t_monitor_options;


typedef struct
{
    GtkWidget  *label;

    GtkWidget  *rcv_label;
    GtkWidget  *sent_label;

    GtkWidget  *rcv_cumulative_label;
    GtkWidget  *sent_cumulative_label;
    
    GtkWidget  *status[SUM];

    gulong     history[SUM][HISTSIZE_STORE];
    gulong     net_max[SUM];
    gulong     net_cumulative[SUM];
    
    t_monitor_options options;
    
    /* for the network part */
    netdata    data;

    /* Panel layout: sortable element buttons and their option pages */
    GtkWidget *opt_element_box;
    GtkWidget *opt_element_button[N_ELEMENTS];
    GtkWidget *opt_element_stack;
    GtkWidget *opt_show[N_ELEMENTS];

    /* Displayed text */
    GtkBox    *opt_vbox;
    GtkWidget *opt_entry;
    GtkWidget *opt_as_bits;
    GtkWidget *opt_short_units;
    GtkWidget *opt_cumulative;
    
    /* Update interval */
    GtkWidget *update_spinner;
    
    /* Network device */
    GtkWidget *net_combo;
    
    /* Maximum */
    GtkWidget *max_use_label;
    GtkWidget *max_entry[SUM];
    GtkBox    *max_hbox[SUM];
    
    /* Color */
    GtkWidget *opt_button[SUM];
    GtkWidget *opt_colorize[SUM];

    /* Digits */
    GtkBox    *opt_digit_spinner_hbox;
    GtkWidget *opt_digit_spinner;
} t_monitor;


typedef struct
{
    XfcePanelPlugin *plugin;

    GtkWidget         *ebox;
    GtkWidget         *box;
    GtkWidget         *ebox_bars;
    GtkWidget         *box_bars;
    GtkWidget         *box_rcv;
    GtkWidget         *box_sent;
    GtkWidget         *tooltip_text;
    guint             timeout_id;
    t_monitor         *monitor;

    /* options dialog */
    GtkWidget  *opt_dialog;
} t_global_monitor;


static void set_progressbar_csscolor(GtkWidget*, GdkRGBA*);

/* ---- auto-device patch: follow the interface carrying the default route ---- */
#define AUTO_DEVICE "auto"

static gboolean is_auto_device (const gchar *device)
{
    return (device == NULL || device[0] == '\0' || strcmp (device, AUTO_DEVICE) == 0);
}

/* Parse /proc/net/route and return the device of the default route with the
 * lowest metric. g_free() the result; NULL when there is no default route. */
#ifdef __linux__
static gchar *find_default_route_device (void)
{
    FILE         *f;
    char          line[256];
    char          iface[64];
    unsigned long dest, metric, best = G_MAXULONG;
    gchar        *best_if = NULL;

    f = fopen ("/proc/net/route", "r");
    if (f == NULL)
        return NULL;

    if (fgets (line, sizeof (line), f) == NULL)  /* skip header */
    {
        fclose (f);
        return NULL;
    }

    while (fgets (line, sizeof (line), f) != NULL)
    {
        /* Iface Destination Gateway Flags RefCnt Use Metric Mask ... */
        if (sscanf (line, "%63s %lx %*x %*x %*d %*d %lu", iface, &dest, &metric) == 3
            && dest == 0UL && metric < best)
        {
            best = metric;
            g_free (best_if);
            best_if = g_strdup (iface);
        }
    }
    fclose (f);
    return best_if;
}
#else
/* TODO: default-route lookup is not implemented for this platform yet;
 * auto mode keeps the currently configured device there. */
static gchar *find_default_route_device (void)
{
    return NULL;
}
#endif

/* The device to hand to init_netload(): the configured one, or in auto mode
 * the one currently carrying the default route. g_free() the result. */
static gchar *resolve_device (const gchar *configured)
{
    if (!is_auto_device (configured))
        return g_strdup (configured);
    return find_default_route_device ();
}
/* ---- end auto-device patch ---- */

/* ---------------------------------------------------------------------------------------------- */
/* Fill order[] from a comma separated list of element names. Unknown and duplicate
 * names are skipped, missing elements are appended in their default order. */
static void parse_element_order(const gchar *str, gint *order)
{
    gboolean used[N_ELEMENTS] = { FALSE };
    gchar **names;
    gint i, j, n = 0;

    names = g_strsplit(str != NULL ? str : "", ",", -1);
    for (i = 0; names[i] != NULL && n < N_ELEMENTS; i++)
    {
        g_strstrip(names[i]);
        for (j = 0; j < N_ELEMENTS; j++)
        {
            if (!used[j] && strcmp(names[i], element_names[j]) == 0)
            {
                used[j] = TRUE;
                order[n++] = j;
                break;
            }
        }
    }
    g_strfreev(names);

    for (j = 0; j < N_ELEMENTS; j++)
    {
        if (!used[j])
            order[n++] = j;
    }
}


/* ---------------------------------------------------------------------------------------------- */
/* Comma separated list of element names, g_free() the result. */
static gchar *format_element_order(const gint *order)
{
    const gchar *names[N_ELEMENTS + 1];
    gint i;

    for (i = 0; i < N_ELEMENTS; i++)
        names[i] = element_names[order[i]];
    names[N_ELEMENTS] = NULL;

    return g_strjoinv(",", (gchar **) names);
}


/* ---------------------------------------------------------------------------------------------- */
static GtkWidget *get_element_widget(t_global_monitor *global, gint element)
{
    switch (element)
    {
        case ELEMENT_TITLE:
            return global->monitor->label;
        case ELEMENT_IN:
            return global->box_rcv;
        case ELEMENT_BARS:
            return global->ebox_bars;
        case ELEMENT_OUT:
            return global->box_sent;
    }
    return NULL;
}


/* ---------------------------------------------------------------------------------------------- */
static void apply_element_order(t_global_monitor *global)
{
    gint i;

    for (i = 0; i < N_ELEMENTS; i++)
        gtk_box_reorder_child(GTK_BOX(global->box),
                              get_element_widget(global, global->monitor->options.order[i]), i);
}

/* ---------------------------------------------------------------------------------------------- */
static gboolean update_monitors(gpointer user_data)
{
   t_global_monitor *global = user_data;
    char buffer[SUM+1][BUFSIZ];
    char buffer_panel[SUM][BUFSIZ];
    char buffer_cumulative[SUM+1][BUFSIZ];
    char buffer_cumulative_panel[SUM][BUFSIZ];
    gchar caption[BUFSIZ];
    gchar caption_cumulative[BUFSIZ];
    gchar received[BUFSIZ];
    gchar sent[BUFSIZ];
    gchar received_cumulative[BUFSIZ];
    gchar sent_cumulative[BUFSIZ];
    gulong net[SUM+1];
    gulong display[SUM+1], max;
    guint64 histcalculate;
    double temp;
    gint i, j;

    /* auto-device patch: switch instantly when the default route moves */
    if (is_auto_device (global->monitor->options.network_device))
    {
        gchar *dev = find_default_route_device ();
        if (dev != NULL && g_strcmp0 (dev, get_name (&(global->monitor->data))) != 0)
        {
            if (!init_netload (&(global->monitor->data), dev))
                global->monitor->data.ifdata.if_name[0] = '\0';
            DBG ("auto: switched netload to %s", dev);
        }
        g_free (dev);
    }

    /* auto-device patch: when the label is shown without a text of its own,
     * display the live device name so the user can see which interface is
     * being followed */
    if (global->monitor->options.use_label
        && global->monitor->options.label_text[0] == '\0'
        && is_auto_device (global->monitor->options.network_device))
    {
        gtk_label_set_text (GTK_LABEL (global->monitor->label),
                            get_name (&(global->monitor->data)));
    }

    if (!get_interface_up(&(global->monitor->data)))
    {
        g_snprintf(caption, sizeof(caption), 
                _("<< %s >> (Interface down)"),
                    get_name(&(global->monitor->data)));
        gtk_label_set_text(GTK_LABEL(global->tooltip_text), caption);

        return TRUE;
    }

    get_current_netload( &(global->monitor->data), &(net[IN]), &(net[OUT]), &(net[TOT]) );
    

    for (i = 0; i < SUM; i++)
    {
        /* update cumulative */
        /* since cumulative is in units rather than units/second, we need to
         * multiply the current value by how long the interval is. */
        global->monitor->net_cumulative[i] += net[i] * global->monitor->options.update_interval / 1000;

        /* correct value to be from 1 ... 100 */
        global->monitor->history[i][0] = net[i];

        histcalculate = 0;
        for( j = 0; j < HISTSIZE_CALCULATE; j++ )
        {
            histcalculate += global->monitor->history[i][j];
        }
        display[i] = histcalculate / HISTSIZE_CALCULATE;
        
        /* shift for next run */
        for( j = HISTSIZE_STORE - 1; j > 0; j-- )
        {
            global->monitor->history[i][j] = global->monitor->history[i][j-1];
        }
        
        /* update maximum */
        if( global->monitor->options.auto_max )
        {
            max = max_array( global->monitor->history[i], HISTSIZE_STORE );
            if( display[i] > global->monitor->net_max[i] )
            {
                global->monitor->net_max[i] = display[i];
            }
            else if( max < global->monitor->net_max[i] * SHRINK_MAX 
                    && global->monitor->net_max[i] * SHRINK_MAX >= MINIMAL_MAX )
            {
                global->monitor->net_max[i] *= SHRINK_MAX;
            }
        }

#ifdef DEBUG        
        switch (i) 
        {
            case IN:
                DBG("input: Max = %lu", global->monitor->net_max[i]);
                break;
                
            case OUT:
                DBG("output: Max = %lu", global->monitor->net_max[i]);
                break;
                
            case TOT:
                DBG("total: Max = %lu", global->monitor->net_max[i]);
                break;
        }
#endif /* DEBUG */
        
        temp = (double)display[i] / global->monitor->net_max[i];
        if (temp > 1)
        {
            temp = 1.0;
        }
        else if (temp < 0)
        {
            temp = 0.0;
        }

        if (global->monitor->options.show_bars)
            gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(global->monitor->status[i]), temp);

        format_byte_humanreadable(buffer[i], BUFSIZ - 1, display[i],
                                  global->monitor->options.digits,
                                  global->monitor->options.values_as_bits, TRUE);

        if (global->monitor->options.use_short_units)
            format_byte_short(buffer_panel[i], BUFSIZ - 1, display[i],
                              global->monitor->options.values_as_bits);
        else
            format_byte_humanreadable(buffer_panel[i], BUFSIZ - 1, display[i],
                                  global->monitor->options.digits,
                                  global->monitor->options.values_as_bits, TRUE);

        if (global->monitor->options.show_cumulative)
        {
            format_byte_humanreadable(buffer_cumulative[i], BUFSIZ - 1,
                                      global->monitor->net_cumulative[i],
                                      global->monitor->options.digits,
                                      global->monitor->options.values_as_bits, FALSE);
            if (global->monitor->options.use_short_units)
                format_byte_short(buffer_cumulative_panel[i], BUFSIZ - 1,
                                  global->monitor->net_cumulative[i],
                                  global->monitor->options.values_as_bits);
            else
                format_byte_humanreadable(buffer_cumulative_panel[i], BUFSIZ - 1,
                                      global->monitor->net_cumulative[i],
                                      global->monitor->options.digits,
                                      global->monitor->options.values_as_bits, FALSE);
        }
    }
    
    format_byte_humanreadable(buffer[TOT], BUFSIZ - 1,
                              (display[IN]+display[OUT]),
                              global->monitor->options.digits,
                              global->monitor->options.values_as_bits, TRUE);
    
    if (global->monitor->options.show_cumulative)
        format_byte_humanreadable(buffer_cumulative[TOT], BUFSIZ - 1,
                                  (global->monitor->net_cumulative[IN]+global->monitor->net_cumulative[OUT]),
                                  global->monitor->options.digits, global->monitor->options.values_as_bits, FALSE);

    {
        char* ip = get_ip_address(&(global->monitor->data));
        g_snprintf(caption, sizeof(caption), 
                   _("<< %s >> (%s)\nAverage of last %d measures\n"
                     "with an interval of %.2fs:\n"
                     "Incoming: %s\nOutgoing: %s\nTotal: %s"),
                    get_name(&(global->monitor->data)), ip ? ip : _("no IP address"),
                    HISTSIZE_CALCULATE, global->monitor->options.update_interval / 1000.0,
                    buffer[IN], buffer[OUT], buffer[TOT]);
        if (global->monitor->options.show_cumulative)
        {
            g_snprintf(caption_cumulative, sizeof(caption_cumulative),
                       _("%s\nCumulative:\n"
                         "Incoming: %s\nOutgoing: %s\nTotal: %s"),
                        caption,
                        buffer_cumulative[IN], buffer_cumulative[OUT], buffer_cumulative[TOT]);
            g_strlcpy(&caption[0], &caption_cumulative[0], BUFSIZ - 1);
        }
        gtk_label_set_text(GTK_LABEL(global->tooltip_text), caption);

        if (global->monitor->options.show_values)
        {
            g_snprintf(received, sizeof(received), "%s", buffer_panel[IN]);
            gtk_label_set_text(GTK_LABEL(global->monitor->rcv_label), received);
            g_snprintf(sent, sizeof(sent), "%s", buffer_panel[OUT]);
            gtk_label_set_text(GTK_LABEL(global->monitor->sent_label), sent);
            if (global->monitor->options.show_cumulative)
            {
                g_snprintf(received_cumulative, sizeof(received_cumulative), "%s", buffer_cumulative_panel[IN]);
                gtk_label_set_text(GTK_LABEL(global->monitor->rcv_cumulative_label), received_cumulative);
                g_snprintf(sent_cumulative, sizeof(sent_cumulative), "%s", buffer_cumulative_panel[OUT]);
                gtk_label_set_text(GTK_LABEL(global->monitor->sent_cumulative_label), sent_cumulative);
            }
        }
    }

    return TRUE;
}


/* ---------------------------------------------------------------------------------------------- */
static void run_update (t_global_monitor *global)
{
    g_clear_handle_id(&global->timeout_id, g_source_remove);

    if (global->monitor->options.update_interval > 0)
    {
        global->timeout_id = g_timeout_add(global->monitor->options.update_interval, update_monitors, global);
    }
}


/* ---------------------------------------------------------------------------------------------- */
static gboolean monitor_set_size(XfcePanelPlugin *plugin, int size, t_global_monitor *global)
{
    gint i;
    XfcePanelPluginMode mode = xfce_panel_plugin_get_mode (plugin);

    DBG("monitor_set_size");

    if (mode == XFCE_PANEL_PLUGIN_MODE_DESKBAR)
    {
        for (i = 0; i < SUM; i++)
            gtk_widget_set_size_request(GTK_WIDGET(global->monitor->status[i]), BORDER, BORDER);
        gtk_widget_set_size_request(GTK_WIDGET(plugin), size, -1);
    }
    else if (mode == XFCE_PANEL_PLUGIN_MODE_VERTICAL)
    {
        for (i = 0; i < SUM; i++)
            gtk_widget_set_size_request(GTK_WIDGET(global->monitor->status[i]), -1, BORDER);
        gtk_widget_set_size_request(GTK_WIDGET(plugin), size, -1);
    }
    else /* mode == XFCE_PANEL_PLUGIN_MODE_HORIZONTAL */
    {
        for (i = 0; i < SUM; i++)
            gtk_widget_set_size_request(GTK_WIDGET(global->monitor->status[i]), BORDER, -1);
        gtk_widget_set_size_request(GTK_WIDGET(plugin), -1, size);
    }

    xnlp_monitor_label_reinit_size_request(XNLP_MONITOR_LABEL(global->monitor->rcv_label));
    xnlp_monitor_label_reinit_size_request(XNLP_MONITOR_LABEL(global->monitor->sent_label));
    xnlp_monitor_label_reinit_size_request(XNLP_MONITOR_LABEL(global->monitor->rcv_cumulative_label));
    xnlp_monitor_label_reinit_size_request(XNLP_MONITOR_LABEL(global->monitor->sent_cumulative_label));
    gtk_container_set_border_width(GTK_CONTAINER(global->box), size > 26 ? 2 : 1);

    return TRUE;
}


/* ---------------------------------------------------------------------------------------------- */
static void monitor_set_mode (XfcePanelPlugin *plugin, XfcePanelPluginMode mode,
                              t_global_monitor *global)
{
    gint i;

    DBG("monitor_set_mode");

    g_clear_handle_id(&global->timeout_id, g_source_remove);

    if (mode == XFCE_PANEL_PLUGIN_MODE_DESKBAR)
    {
        gtk_orientable_set_orientation(GTK_ORIENTABLE(global->box), GTK_ORIENTATION_VERTICAL);
        gtk_orientable_set_orientation(GTK_ORIENTABLE(global->box_bars), GTK_ORIENTATION_VERTICAL);
        gtk_label_set_angle(GTK_LABEL(global->monitor->label), 0);
        gtk_label_set_angle(GTK_LABEL(global->monitor->rcv_label), 0);
        gtk_label_set_angle(GTK_LABEL(global->monitor->sent_label), 0);
        gtk_label_set_angle(GTK_LABEL(global->monitor->rcv_cumulative_label), 0);
        gtk_label_set_angle(GTK_LABEL(global->monitor->sent_cumulative_label), 0);
        gtk_orientable_set_orientation(GTK_ORIENTABLE(global->box_rcv), GTK_ORIENTATION_VERTICAL);
        gtk_orientable_set_orientation(GTK_ORIENTABLE(global->box_sent), GTK_ORIENTATION_VERTICAL);
        for (i = 0; i < SUM; i++)
        {
            gtk_orientable_set_orientation(GTK_ORIENTABLE(global->monitor->status[i]),GTK_ORIENTATION_HORIZONTAL);
            gtk_progress_bar_set_inverted(GTK_PROGRESS_BAR(global->monitor->status[i]), FALSE);
        }
    }
    else if (mode == XFCE_PANEL_PLUGIN_MODE_VERTICAL)
    {
        gtk_orientable_set_orientation(GTK_ORIENTABLE(global->box), GTK_ORIENTATION_VERTICAL);
        gtk_orientable_set_orientation(GTK_ORIENTABLE(global->box_bars), GTK_ORIENTATION_VERTICAL);
        gtk_label_set_angle(GTK_LABEL(global->monitor->label), 270);
        gtk_label_set_angle(GTK_LABEL(global->monitor->rcv_label), 270);
        gtk_label_set_angle(GTK_LABEL(global->monitor->sent_label), 270);
        gtk_label_set_angle(GTK_LABEL(global->monitor->rcv_cumulative_label), 270);
        gtk_label_set_angle(GTK_LABEL(global->monitor->sent_cumulative_label), 270);
        gtk_orientable_set_orientation(GTK_ORIENTABLE(global->box_rcv), GTK_ORIENTATION_HORIZONTAL);
        gtk_orientable_set_orientation(GTK_ORIENTABLE(global->box_sent), GTK_ORIENTATION_HORIZONTAL);
        for (i = 0; i < SUM; i++)
        {
            gtk_orientable_set_orientation(GTK_ORIENTABLE(global->monitor->status[i]),GTK_ORIENTATION_HORIZONTAL);
            gtk_progress_bar_set_inverted(GTK_PROGRESS_BAR(global->monitor->status[i]), FALSE);
        }
    }
    else /* mode == XFCE_PANEL_PLUGIN_MODE_HORIZONTAL */
    {
        gtk_orientable_set_orientation(GTK_ORIENTABLE(global->box), GTK_ORIENTATION_HORIZONTAL);
        gtk_orientable_set_orientation(GTK_ORIENTABLE(global->box_bars), GTK_ORIENTATION_HORIZONTAL);
        gtk_label_set_angle(GTK_LABEL(global->monitor->label), 0);
        gtk_label_set_angle(GTK_LABEL(global->monitor->rcv_label), 0);
        gtk_label_set_angle(GTK_LABEL(global->monitor->sent_label), 0);
        gtk_label_set_angle(GTK_LABEL(global->monitor->rcv_cumulative_label), 0);
        gtk_label_set_angle(GTK_LABEL(global->monitor->sent_cumulative_label), 0);
        gtk_orientable_set_orientation(GTK_ORIENTABLE(global->box_rcv), GTK_ORIENTATION_VERTICAL);
        gtk_orientable_set_orientation(GTK_ORIENTABLE(global->box_sent), GTK_ORIENTATION_VERTICAL);
        for (i = 0; i < SUM; i++)
        {
            gtk_orientable_set_orientation(GTK_ORIENTABLE(global->monitor->status[i]),GTK_ORIENTATION_VERTICAL);
            gtk_progress_bar_set_inverted(GTK_PROGRESS_BAR(global->monitor->status[i]), TRUE);
        }
    }

    monitor_set_size(plugin, xfce_panel_plugin_get_size(plugin), global);

    run_update( global );
}

/* ---------------------------------------------------------------------------------------------- */
static gboolean tooltip_cb(GtkWidget *widget, gint x, gint y, gboolean keyboard, GtkTooltip *tooltip, t_global_monitor *global)
{
    gtk_tooltip_set_custom(tooltip, global->tooltip_text);
    return TRUE;
}

/* ---------------------------------------------------------------------------------------------- */
static void monitor_free(XfcePanelPlugin *plugin, t_global_monitor *global)
{
    g_clear_handle_id(&global->timeout_id, g_source_remove);

    g_free(global->monitor->options.label_text);

    gtk_widget_destroy(global->tooltip_text);
    
    close_netload( &(global->monitor->data) );

    g_free(global);
}


/* ---------------------------------------------------------------------------------------------- */
static t_global_monitor * monitor_new(XfcePanelPlugin *plugin)
{
    t_global_monitor *global;
    gint i;
    GtkCssProvider *css_provider;

    global = g_new0(t_global_monitor, 1);
    global->timeout_id = 0;
    global->ebox = gtk_event_box_new();
    gtk_event_box_set_visible_window(GTK_EVENT_BOX(global->ebox), FALSE);
    gtk_event_box_set_above_child(GTK_EVENT_BOX(global->ebox), TRUE);
    gtk_widget_set_has_tooltip(global->ebox, TRUE);
    g_signal_connect(global->ebox, "query-tooltip", G_CALLBACK(tooltip_cb), global);
    gtk_widget_show(global->ebox);

    global->tooltip_text = gtk_label_new(NULL);
    g_object_ref(global->tooltip_text);

    global->plugin = plugin;
    xfce_panel_plugin_add_action_widget (plugin, global->ebox);

    global->monitor = g_new(t_monitor, 1);
    global->monitor->options.label_text = g_strdup(_(DEFAULT_TEXT));
    global->monitor->options.network_device = g_strdup("");
    global->monitor->options.old_network_device = g_strdup("");
    global->monitor->options.use_label = TRUE;
    global->monitor->options.show_values = FALSE;
    global->monitor->options.values_as_bits = FALSE;
    global->monitor->options.use_short_units = FALSE;
    global->monitor->options.show_bars = TRUE;
    global->monitor->options.auto_max = TRUE;
    global->monitor->options.update_interval = UPDATE_TIMEOUT;
    global->monitor->options.show_cumulative = FALSE;
    parse_element_order(DEFAULT_ORDER, global->monitor->options.order);

    for (i = 0; i < SUM; i++)
    {
        gdk_rgba_parse(&global->monitor->options.color[i], DEFAULT_COLOR[i]);

        global->monitor->history[i][0] = 0;
        global->monitor->history[i][1] = 0;
        global->monitor->history[i][2] = 0;
        global->monitor->history[i][3] = 0;

        global->monitor->net_max[i]    = INIT_MAX;
        global->monitor->net_cumulative[i] = 0;
        
        global->monitor->options.max[i] = INIT_MAX;
    }

    /* Create widget containers */
    global->box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    gtk_container_set_border_width(GTK_CONTAINER(global->box), 2);
    gtk_widget_show(GTK_WIDGET(global->box));

    /* Create the title label */
    global->monitor->label = gtk_label_new(global->monitor->options.label_text);
    gtk_widget_set_name(GTK_WIDGET(global->monitor->label), "netload-title");
    gtk_box_pack_start(GTK_BOX(global->box),
                       GTK_WIDGET(global->monitor->label),
                       TRUE, FALSE, 2);

    /* Create sent and received labels */
    global->monitor->rcv_label = xnlp_monitor_label_new("-");
    global->monitor->sent_label = xnlp_monitor_label_new("-");
    global->monitor->rcv_cumulative_label = xnlp_monitor_label_new("-");
    global->monitor->sent_cumulative_label = xnlp_monitor_label_new("-");

    global->box_rcv = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);

    gtk_widget_set_halign(global->monitor->rcv_label,GTK_ALIGN_CENTER);
    gtk_widget_set_valign(global->monitor->rcv_label,GTK_ALIGN_CENTER);
    gtk_widget_set_halign(global->monitor->rcv_cumulative_label,GTK_ALIGN_CENTER);
    gtk_widget_set_valign(global->monitor->rcv_cumulative_label,GTK_ALIGN_CENTER);

    gtk_box_pack_start(GTK_BOX(global->box_rcv),
                       GTK_WIDGET(global->monitor->rcv_label),
                       TRUE, FALSE, 0);
    
    gtk_box_pack_start(GTK_BOX(global->box_rcv),
                       GTK_WIDGET(global->monitor->rcv_cumulative_label),
                       TRUE, FALSE, 0);

    gtk_container_add(GTK_CONTAINER(global->box), GTK_WIDGET(global->box_rcv));

    /* Create the progress bars */
    global->ebox_bars = gtk_event_box_new();
    gtk_event_box_set_visible_window(GTK_EVENT_BOX(global->ebox_bars), FALSE);
    gtk_event_box_set_above_child(GTK_EVENT_BOX(global->ebox_bars), TRUE);
    gtk_widget_show(global->ebox_bars);
    global->box_bars = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_show(global->box_bars);
    for (i = 0; i < SUM; i++)
    {
        global->monitor->status[i] = GTK_WIDGET(gtk_progress_bar_new());
        css_provider = gtk_css_provider_new ();
        gtk_style_context_add_provider (
            GTK_STYLE_CONTEXT (gtk_widget_get_style_context (GTK_WIDGET (global->monitor->status[i]))),
            GTK_STYLE_PROVIDER (css_provider),
            GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
        gtk_css_provider_load_from_data (css_provider, "\
            progressbar.horizontal trough { min-height: 4px; }\
            progressbar.horizontal progress { min-height: 4px; }\
            progressbar.vertical trough { min-width: 4px; }\
            progressbar.vertical progress { min-width: 4px; }",
             -1, NULL);
        g_object_set_data(G_OBJECT(global->monitor->status[i]), "css_provider", css_provider);

        gtk_box_pack_start(GTK_BOX(global->box_bars),
                           GTK_WIDGET(global->monitor->status[i]), FALSE, FALSE, 0);
        gtk_widget_show(global->monitor->status[i]);
    }
    gtk_container_add(GTK_CONTAINER(global->ebox_bars), GTK_WIDGET(global->box_bars));
    gtk_container_add(GTK_CONTAINER(global->box), GTK_WIDGET(global->ebox_bars));

    /* Append labels for sent after the progress bars */
    global->box_sent = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);

    gtk_widget_set_halign(global->monitor->sent_label,GTK_ALIGN_CENTER);
    gtk_widget_set_valign(global->monitor->sent_label,GTK_ALIGN_CENTER);
    gtk_widget_set_halign(global->monitor->sent_cumulative_label,GTK_ALIGN_CENTER);
    gtk_widget_set_valign(global->monitor->sent_cumulative_label,GTK_ALIGN_CENTER);

    gtk_box_pack_start(GTK_BOX(global->box_sent),
                       GTK_WIDGET(global->monitor->sent_label),
                       TRUE, FALSE, 0);

    gtk_box_pack_start(GTK_BOX(global->box_sent),
                       GTK_WIDGET(global->monitor->sent_cumulative_label),
                       TRUE, FALSE, 0);

    gtk_container_add(GTK_CONTAINER(global->box), GTK_WIDGET(global->box_sent));

    gtk_container_add(GTK_CONTAINER(global->ebox), GTK_WIDGET(global->box));

    return global;
}

/* ---------------------------------------------------------------------------------------------- */
static void set_progressbar_csscolor(GtkWidget* pbar, GdkRGBA* color)
{
    gchar *color_str = gdk_rgba_to_string(color);
    gchar *css = g_strdup_printf("progressbar progress { background-color: %s; border-color: %s; background-image: none; }",
                                 color_str, color_str);
    DBG("setting pbar css to %s", css);
    gtk_css_provider_load_from_data (g_object_get_data(G_OBJECT(pbar),"css_provider"), css, strlen(css), NULL);
    g_free(css);
    g_free(color_str);
}

/* ---------------------------------------------------------------------------------------------- */
static void setup_monitor(t_global_monitor *global, gboolean supress_warnings)
{
    gint i;

    g_clear_handle_id(&global->timeout_id, g_source_remove);

    apply_element_order(global);

    /* Reserve all four cells before values are shown, including on startup. */
    xnlp_monitor_label_set_short_units(XNLP_MONITOR_LABEL(global->monitor->rcv_label),
                                      global->monitor->options.use_short_units);
    xnlp_monitor_label_set_short_units(XNLP_MONITOR_LABEL(global->monitor->sent_label),
                                      global->monitor->options.use_short_units);
    xnlp_monitor_label_set_short_units(XNLP_MONITOR_LABEL(global->monitor->rcv_cumulative_label),
                                      global->monitor->options.use_short_units);
    xnlp_monitor_label_set_short_units(XNLP_MONITOR_LABEL(global->monitor->sent_cumulative_label),
                                      global->monitor->options.use_short_units);

    /* Show title label? */
    if (global->monitor->options.use_label)
    {
        gtk_label_set_text(GTK_LABEL(global->monitor->label), global->monitor->options.label_text);
        gtk_widget_show(global->monitor->label);
    }
    else
        gtk_widget_hide(global->monitor->label);

    /* Show current? */
    if (global->monitor->options.show_values)
    {
        gtk_widget_show(global->box_rcv);
        gtk_widget_show(global->box_sent);
        gtk_widget_show(global->monitor->rcv_label);
        gtk_widget_show(global->monitor->sent_label);
    }
    else
    {
        gtk_widget_hide(global->box_rcv);
        gtk_widget_hide(global->box_sent);
        gtk_widget_hide(global->monitor->rcv_label);
        gtk_widget_hide(global->monitor->sent_label);
    }

    /* Show cumulative? */
    if (global->monitor->options.show_values && global->monitor->options.show_cumulative)
    {
        gtk_widget_show(global->monitor->rcv_cumulative_label);
        gtk_widget_show(global->monitor->sent_cumulative_label);
    }
    else
    {
        gtk_widget_hide(global->monitor->rcv_cumulative_label);
        gtk_widget_hide(global->monitor->sent_cumulative_label);
    }

    if (global->monitor->options.colorize_values)
    {
        xnlp_monitor_label_set_color(XNLP_MONITOR_LABEL(global->monitor->rcv_label),
                             &global->monitor->options.color[IN]);
        xnlp_monitor_label_set_color(XNLP_MONITOR_LABEL(global->monitor->sent_label),
                             &global->monitor->options.color[OUT]);
        xnlp_monitor_label_set_color(XNLP_MONITOR_LABEL(global->monitor->rcv_cumulative_label),
                             &global->monitor->options.color[IN]);
        xnlp_monitor_label_set_color(XNLP_MONITOR_LABEL(global->monitor->sent_cumulative_label),
                             &global->monitor->options.color[OUT]);
    }
    else
    {
        DBG("resetting label colors");
        xnlp_monitor_label_set_color(XNLP_MONITOR_LABEL(global->monitor->rcv_label), NULL);
        xnlp_monitor_label_set_color(XNLP_MONITOR_LABEL(global->monitor->sent_label), NULL);
        xnlp_monitor_label_set_color(XNLP_MONITOR_LABEL(global->monitor->rcv_cumulative_label), NULL);
        xnlp_monitor_label_set_color(XNLP_MONITOR_LABEL(global->monitor->sent_cumulative_label), NULL);
    }

    /* Setup the progress bars */
    if (global->monitor->options.show_bars)
    {
        gtk_widget_show(global->ebox_bars);
        for (i = 0; i < SUM; i++)
        {
            /* Automatic or fixed maximum */
            if (global->monitor->options.auto_max)
                global->monitor->net_max[i] = INIT_MAX;
            else
                global->monitor->net_max[i] = global->monitor->options.max[i];

            /* Set bar colors */
            set_progressbar_csscolor(global->monitor->status[i], &global->monitor->options.color[i]);
        }
    }
    else
    {
        gtk_widget_hide(global->ebox_bars);
    }

    /* auto-device patch: resolve auto to the current default-route device;
     * NULL = no default route (yet): init without a device, ticks re-resolve */
    gchar *init_dev = resolve_device (global->monitor->options.network_device);
    if (!init_netload( &(global->monitor->data), init_dev != NULL ? init_dev : "")
        && !supress_warnings)
    {
        xfce_dialog_show_error (NULL, NULL,
        _("%s: Error in initializing:\n%s"),
            _(APP_NAME),
            _(errormessages[
                global->monitor->data.errorcode == 0 
              ? INTERFACE_NOT_FOUND
              : global->monitor->data.errorcode ]));
    }
    g_free (init_dev);
    
    g_free(global->monitor->options.old_network_device);
    global->monitor->options.old_network_device = g_strdup(global->monitor->options.network_device);

    monitor_set_mode(global->plugin, xfce_panel_plugin_get_mode(global->plugin), global);

    run_update( global );
}


/* ---------------------------------------------------------------------------------------------- */
static void monitor_read_config(XfcePanelPlugin *plugin, t_global_monitor *global)
{
    const char *value;
    char *file;
    XfceRc *rc;
    
    if (!(file = xfce_panel_plugin_lookup_rc_file (plugin))
        && !(file = xfce_panel_plugin_save_location (plugin, TRUE)))
        return;
    
    rc = xfce_rc_simple_open (file, FALSE);
    g_free (file);

    if (!rc)
        return;

    global->monitor->options.use_label = xfce_rc_read_bool_entry (rc, "Use_Label", TRUE);
    global->monitor->options.show_values = xfce_rc_read_bool_entry (rc, "Show_Values", FALSE);
    global->monitor->options.show_bars = xfce_rc_read_bool_entry (rc, "Show_Bars", TRUE);
    global->monitor->options.colorize_values = xfce_rc_read_bool_entry (rc, "Colorize_Values", FALSE);
    /* safety net for broken or hand-edited configs: never show an empty plugin */
    if (!global->monitor->options.use_label && !global->monitor->options.show_bars
        && !global->monitor->options.show_values)
        global->monitor->options.show_bars = TRUE;

    parse_element_order(xfce_rc_read_entry (rc, "Order", DEFAULT_ORDER),
                     global->monitor->options.order);

    if ((value = xfce_rc_read_entry (rc, "Color_In", NULL)) != NULL)
    {
        gdk_rgba_parse(&global->monitor->options.color[IN], value);
    }
    if ((value = xfce_rc_read_entry (rc, "Color_Out", NULL)) != NULL)
    {
        gdk_rgba_parse(&global->monitor->options.color[OUT], value);
    }
    /* an empty text is valid: in auto mode it shows the device name */
    if ((value = xfce_rc_read_entry (rc, "Text", NULL)) != NULL)
    {
        g_free(global->monitor->options.label_text);
        global->monitor->options.label_text = g_strdup(value);
    }

    if ((value = xfce_rc_read_entry (rc, "Network_Device", NULL)) && *value)
    {
        g_free(global->monitor->options.network_device);
        global->monitor->options.network_device = g_strdup(value);
    }    
    if ((value = xfce_rc_read_entry (rc, "Max_In", NULL)) != NULL)
    {
        global->monitor->options.max[IN] = strtol (value, NULL, 0); 
    }
    if ((value = xfce_rc_read_entry (rc, "Max_Out", NULL)) != NULL)
    {
        global->monitor->options.max[OUT] = strtol (value, NULL, 0);
    }
    
    global->monitor->options.auto_max = xfce_rc_read_bool_entry (rc, "Auto_Max", TRUE);
    
    global->monitor->options.update_interval = 
        xfce_rc_read_int_entry (rc, "Update_Interval", UPDATE_TIMEOUT);

    global->monitor->options.show_cumulative = xfce_rc_read_int_entry (rc, "Show_Cumulative", FALSE);

    global->monitor->options.values_as_bits = xfce_rc_read_bool_entry (rc, "Values_As_Bits", FALSE);

    global->monitor->options.use_short_units = xfce_rc_read_bool_entry (rc, "Use_Short_Units", FALSE);

    global->monitor->options.digits = xfce_rc_read_int_entry (rc, "Digits", 2);

    DBG("monitor_read_config");
    setup_monitor(global, TRUE);

    xfce_rc_close (rc);
}


/* ---------------------------------------------------------------------------------------------- */
static void monitor_write_config(XfcePanelPlugin *plugin, t_global_monitor *global)
{
    XfceRc *rc;
    char *file;
    char value[20];

    if (!(file = xfce_panel_plugin_save_location (plugin, TRUE)))
        return;
    
    rc = xfce_rc_simple_open (file, FALSE);
    g_free (file);

    if (!rc)
        return;

    xfce_rc_write_bool_entry (rc, "Use_Label", global->monitor->options.use_label);
    xfce_rc_write_bool_entry (rc, "Show_Values", global->monitor->options.show_values);
    xfce_rc_write_bool_entry (rc, "Show_Bars", global->monitor->options.show_bars);
    xfce_rc_write_bool_entry (rc, "Colorize_Values", global->monitor->options.colorize_values);

    gchar *color_in = gdk_rgba_to_string(&global->monitor->options.color[IN]);
    xfce_rc_write_entry (rc, "Color_In", color_in);
    g_free (color_in);

    gchar *color_out = gdk_rgba_to_string(&global->monitor->options.color[OUT]);
    xfce_rc_write_entry (rc, "Color_Out", color_out);
    g_free (color_out);

    xfce_rc_write_entry (rc, "Text", global->monitor->options.label_text ?
                                     global->monitor->options.label_text : "");

    xfce_rc_write_entry (rc, "Network_Device", global->monitor->options.network_device ? 
                                               global->monitor->options.network_device : "");
    
    g_snprintf(value, 20, "%lu", global->monitor->options.max[IN]);
    xfce_rc_write_entry (rc, "Max_In", value);
    
    g_snprintf(value, 20, "%lu", global->monitor->options.max[OUT]);
    xfce_rc_write_entry (rc, "Max_Out", value);
    
    xfce_rc_write_bool_entry (rc, "Auto_Max", global->monitor->options.auto_max);
    
    xfce_rc_write_int_entry (rc, "Update_Interval", global->monitor->options.update_interval);

    xfce_rc_write_int_entry (rc, "Show_Cumulative", global->monitor->options.show_cumulative);

    xfce_rc_write_bool_entry (rc, "Values_As_Bits", global->monitor->options.values_as_bits);

    xfce_rc_write_bool_entry (rc, "Use_Short_Units", global->monitor->options.use_short_units);

    xfce_rc_write_int_entry (rc, "Digits", global->monitor->options.digits);

    gchar *order = format_element_order(global->monitor->options.order);
    xfce_rc_write_entry (rc, "Order", order);
    g_free (order);

    xfce_rc_close (rc);
}


/* ---------------------------------------------------------------------------------------------- */
static void monitor_apply_options(t_global_monitor *global)
{
    gint i;

    g_free(global->monitor->options.label_text);

    global->monitor->options.label_text =
        g_strdup(gtk_entry_get_text(GTK_ENTRY(global->monitor->opt_entry)));

    /* auto-device patch: any "auto ..." selection keeps auto mode */
    gchar *selected = gtk_combo_box_text_get_active_text(GTK_COMBO_BOX_TEXT(global->monitor->net_combo));
    if (selected != NULL && g_str_has_prefix (selected, AUTO_DEVICE)
        && (selected[strlen (AUTO_DEVICE)] == '\0' || selected[strlen (AUTO_DEVICE)] == ' '))
    {
        g_free (selected);
        selected = g_strdup (AUTO_DEVICE);
    }
    g_free (global->monitor->options.network_device);
    global->monitor->options.network_device = selected;
    
    for( i = 0; i < SUM; i++ )
    {
        global->monitor->options.max[i] = 
            strtol(gtk_entry_get_text(GTK_ENTRY(global->monitor->max_entry[i])), NULL, 0) * 1024;
    }
    
    global->monitor->options.update_interval = 
        (gint)(gtk_spin_button_get_value( 
            GTK_SPIN_BUTTON(global->monitor->update_spinner) ) * 1000 + 0.5);
    
    global->monitor->options.digits = (gint)(gtk_spin_button_get_value(
        GTK_SPIN_BUTTON(global->monitor->opt_digit_spinner)));

    setup_monitor(global, FALSE);
    DBG("monitor_apply_options_cb");
}


/* ---------------------------------------------------------------------------------------------- */
static gboolean is_element_shown(t_global_monitor *global, gint element)
{
    switch (element)
    {
        case ELEMENT_TITLE:
            return global->monitor->options.use_label;
        case ELEMENT_IN:
        case ELEMENT_OUT:
            return global->monitor->options.show_values;
        case ELEMENT_BARS:
            return global->monitor->options.show_bars;
    }
    return FALSE;
}


/* ---------------------------------------------------------------------------------------------- */
/* Refresh the dialog widgets that depend on which elements are shown */
static void update_element_widgets(t_global_monitor *global)
{
    gint i, n_shown;
    gboolean shown, last;
    GtkStyleContext *context;

    n_shown = (global->monitor->options.use_label ? 1 : 0)
            + (global->monitor->options.show_values ? 1 : 0)
            + (global->monitor->options.show_bars ? 1 : 0);

    for (i = 0; i < N_ELEMENTS; i++)
    {
        shown = is_element_shown(global, i);

        /* the last shown element can't be hidden, the plugin would vanish from the panel */
        last = shown && n_shown == 1;
        gtk_widget_set_sensitive(global->monitor->opt_show[i], !last);
        gtk_widget_set_tooltip_text(global->monitor->opt_show[i],
                                    last ? _("At least one element must stay visible.") : NULL);

        /* dim the buttons of hidden elements */
        context = gtk_widget_get_style_context(
                    gtk_bin_get_child(GTK_BIN(global->monitor->opt_element_button[i])));
        if (shown)
            gtk_style_context_remove_class(context, GTK_STYLE_CLASS_DIM_LABEL);
        else
            gtk_style_context_add_class(context, GTK_STYLE_CLASS_DIM_LABEL);
        gtk_widget_set_tooltip_text(global->monitor->opt_element_button[i],
                                    shown ? NULL : _("Hidden in panel"));
    }

    gtk_widget_set_sensitive(global->monitor->opt_entry, global->monitor->options.use_label);
    for (i = 0; i < SUM; i++)
        gtk_widget_set_sensitive(global->monitor->opt_colorize[i],
                                 global->monitor->options.show_values);
    gtk_widget_set_sensitive(GTK_WIDGET(global->monitor->opt_digit_spinner_hbox),
                             global->monitor->options.show_values);
}


/* ---------------------------------------------------------------------------------------------- */
static void label_changed(GtkWidget *button, t_global_monitor *global)
{
    g_free(global->monitor->options.label_text);

    global->monitor->options.label_text =
        g_strdup(gtk_entry_get_text(GTK_ENTRY(global->monitor->opt_entry)));

    setup_monitor(global, FALSE);
    DBG("label_changed");
}


/* ---------------------------------------------------------------------------------------------- */
static void max_label_changed(GtkWidget *button, t_global_monitor *global)
{
    gint i;
    for( i = 0; i < SUM; i++ )
    {
        global->monitor->options.max[i] = 
            strtol(gtk_entry_get_text(GTK_ENTRY(global->monitor->max_entry[i])), NULL, 0) * 1024;
    }

    setup_monitor(global, FALSE);
    DBG("max_label_changed");
}


/* ---------------------------------------------------------------------------------------------- */
static void show_element_toggled(GtkWidget *check_button, t_global_monitor *global)
{
    gint element = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(check_button), "element"));
    gboolean active = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(check_button));

    if (active == is_element_shown(global, element))
        return;

    switch (element)
    {
        case ELEMENT_TITLE:
            global->monitor->options.use_label = active;
            break;
        case ELEMENT_IN:
        case ELEMENT_OUT:
            /* incoming and outgoing values share one option for now */
            global->monitor->options.show_values = active;
            gtk_toggle_button_set_active(
                GTK_TOGGLE_BUTTON(global->monitor->opt_show[element == ELEMENT_IN ? ELEMENT_OUT : ELEMENT_IN]),
                active);
            break;
        case ELEMENT_BARS:
            global->monitor->options.show_bars = active;
            break;
    }

    update_element_widgets(global);
    setup_monitor(global, FALSE);
    DBG("show_element_toggled");
}

/* ---------------------------------------------------------------------------------------------- */
static void cumulative_toggled(GtkWidget *check_button, t_global_monitor *global)
{
    global->monitor->options.show_cumulative = !global->monitor->options.show_cumulative;
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(global->monitor->opt_cumulative),
                                 global->monitor->options.show_cumulative);

    setup_monitor(global, FALSE);
    DBG("cumulative_toggled");
}

/* ---------------------------------------------------------------------------------------------- */
static void as_bits_toggled(GtkWidget *check_button, t_global_monitor *global)
{
    global->monitor->options.values_as_bits = !global->monitor->options.values_as_bits;
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(global->monitor->opt_as_bits),
                                 global->monitor->options.values_as_bits);

    setup_monitor(global, FALSE);
    DBG("label_toggled");
}

/* ---------------------------------------------------------------------------------------------- */
static void short_units_toggled(GtkWidget *check_button, t_global_monitor *global)
{
    global->monitor->options.use_short_units =
        gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(check_button));
    setup_monitor(global, FALSE);
}

/* ---------------------------------------------------------------------------------------------- */
static void max_label_toggled(GtkWidget *check_button, t_global_monitor *global)
{
    gint i;
    
    global->monitor->options.auto_max = !global->monitor->options.auto_max;
    
    for( i = 0; i < SUM; i++ )
    {
        gtk_widget_set_sensitive(GTK_WIDGET(global->monitor->max_hbox[i]),
                                     !(global->monitor->options.auto_max));
        
        /* reset maximum if necessary */
        if( global->monitor->options.auto_max )
        {
            global->monitor->net_max[i] = INIT_MAX;
        }
    }
    setup_monitor(global, FALSE);
    DBG("max_label_toggled");

}


/* ---------------------------------------------------------------------------------------------- */
static void colorize_values_toggled(GtkWidget *check_button, t_global_monitor *global)
{
    gboolean active = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(check_button));
    gint i;

    if (active == global->monitor->options.colorize_values)
        return;

    /* incoming and outgoing values share one option for now */
    global->monitor->options.colorize_values = active;
    for (i = 0; i < SUM; i++)
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(global->monitor->opt_colorize[i]), active);

    setup_monitor(global, FALSE);
    DBG("colorize_values_toggled");
}


/* ---------------------------------------------------------------------------------------------- */
static void change_color(GtkWidget *button, t_global_monitor *global, gint type)
{
    gtk_color_chooser_get_rgba(GTK_COLOR_CHOOSER(button), &global->monitor->options.color[type]);
    setup_monitor(global, FALSE);

    gchar *color_str = gdk_rgba_to_string(&global->monitor->options.color[type]);
    DBG("change_color(%d) with %s", type, color_str);
    g_free(color_str);
}


/* ---------------------------------------------------------------------------------------------- */
static void change_color_in(GtkWidget *button, t_global_monitor *global)
{
    change_color(button, global, IN);
}


/* ---------------------------------------------------------------------------------------------- */
static void change_color_out(GtkWidget *button, t_global_monitor *global)
{
    change_color(button, global, OUT);
}


/* ---------------------------------------------------------------------------------------------- */
static void
monitor_dialog_response (GtkWidget *dlg, int response, t_global_monitor *global)
{
    if (response == GTK_RESPONSE_HELP) {
        xfce_dialog_show_help (GTK_WINDOW (dlg), PACKAGE_NAME, NULL, NULL);
    }
    else {
        monitor_apply_options (global);
        gtk_widget_destroy (dlg);
        monitor_write_config (global->plugin, global);
    }
}

/* ---------------------------------------------------------------------------------------------- */
static void digits_spinner_changed(GtkWidget *spinner, t_global_monitor *global)
{
    global->monitor->options.digits = (gint) gtk_spin_button_get_value(
                                            GTK_SPIN_BUTTON(global->monitor->opt_digit_spinner));
    setup_monitor(global, FALSE);
    DBG("digits spinner changed");
}

static void
monitor_show_about (XfcePanelPlugin *plugin, t_global_monitor *global)
{
    const gchar *auth[] = {
      "Benedikt Meurer <benedikt.meurer@unix-ag.uni-siegen.de>",
      "Bernhard Walle <bernhard.walle@gmx.de>",
      "Hendrik Scholz <hscholz@raisdorf.net> (Wormulon code base)",
      "Florian Rivoal <frivoal@xfce.org>",
      "Simon Steinbeiß <simon@xfce.org>", NULL };

#if LIBXFCE4PANEL_CHECK_VERSION(4, 21, 4)
    xfce_panel_gtk_show_about_dialog (
#else
    gtk_show_about_dialog (NULL,
#endif
      "logo-icon-name", "org.xfce.panel.netload",
      "license", xfce_get_license_text (XFCE_LICENSE_TEXT_GPL),
      "version", VERSION_FULL,
      "program-name", PACKAGE_NAME,
      "comments", _("Display the current load of a network interface in the panel"),
      "website", "https://docs.xfce.org/panel-plugins/xfce4-netload-plugin/start",
      "copyright", "Copyright \302\251 2003-" COPYRIGHT_YEAR " The Xfce development team",
      "authors", auth, NULL);
}

static gboolean add_interface(const gchar *name, gpointer ignore, t_global_monitor *global)
{
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(global->monitor->net_combo), name);
    if (strcmp(name, global->monitor->options.network_device) == 0) {
        GtkTreeModel *model = gtk_combo_box_get_model(GTK_COMBO_BOX(global->monitor->net_combo));
        gint n_items = gtk_tree_model_iter_n_children(model, NULL);
        gtk_combo_box_set_active(GTK_COMBO_BOX(global->monitor->net_combo), n_items - 1);
    }

    return FALSE;
}

static gint monitor_populate_interface_list(t_global_monitor *global)
{
    gint   count = 0;

    /* auto-device patch: offer "auto" — labeled with the device it currently
     * resolves to — and preselect it when configured */
    gchar *cur = find_default_route_device ();
    gchar *entry = cur != NULL ? g_strdup_printf (AUTO_DEVICE " (%s)", cur)
                : g_strdup (AUTO_DEVICE);
    gtk_combo_box_text_prepend_text (GTK_COMBO_BOX_TEXT (global->monitor->net_combo),
                                     entry);
    if (is_auto_device (global->monitor->options.network_device))
        gtk_combo_box_set_active (GTK_COMBO_BOX (global->monitor->net_combo), 0);
    g_free (entry);
    g_free (cur);

#if defined(__linux__) || defined(__OpenBSD__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__APPLE__)
    struct ifaddrs *addrs = NULL, *addr;

    if (getifaddrs(&addrs) == 0)
    {
        GTree *found_ifaces = g_tree_new((GCompareFunc) strcmp);

        for (addr = addrs; addr != NULL; addr = addr->ifa_next)
        {
            if (addr->ifa_name != NULL && g_tree_lookup(found_ifaces, addr->ifa_name) == NULL)
            {
                DBG("Found interface: %s", addr->ifa_name);
                g_tree_insert(found_ifaces, addr->ifa_name, GUINT_TO_POINTER(TRUE));
                ++count;
            }
        }

        g_tree_foreach(found_ifaces, (GTraverseFunc) add_interface, global);

        g_tree_unref(found_ifaces);
        freeifaddrs(addrs);
    }
#endif /* __linux__ || __OpenBSD__ || __FreeBSD__ || __NetBSD__ || __APPLE__ */

    return count + 1;  /* +1 for the auto entry */
}

/* ---------------------------------------------------------------------------------------------- */
/* Panel layout: one button per element. The buttons work as tabs for the option
 * pages below them and can be sorted by drag and drop. */
static const GtkTargetEntry element_targets[] = {
    { "XNLP_PANEL_ELEMENT", GTK_TARGET_SAME_APP, 0 }
};


/* ---------------------------------------------------------------------------------------------- */
/* Move the button of an element to pos and apply the new order to the panel */
static void move_element(t_global_monitor *global, gint element, gint pos)
{
    GList *children, *li;
    gint i = 0;

    gtk_box_reorder_child(GTK_BOX(global->monitor->opt_element_box),
                          global->monitor->opt_element_button[element], pos);

    children = gtk_container_get_children(GTK_CONTAINER(global->monitor->opt_element_box));
    for (li = children; li != NULL && i < N_ELEMENTS; li = li->next)
        global->monitor->options.order[i++] =
            GPOINTER_TO_INT(g_object_get_data(G_OBJECT(li->data), "element"));
    g_list_free(children);

    apply_element_order(global);
    DBG("move_element");
}


/* ---------------------------------------------------------------------------------------------- */
static void element_button_toggled(GtkWidget *button, t_global_monitor *global)
{
    gint element = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(button), "element"));

    if (gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(button)))
        gtk_stack_set_visible_child_name(GTK_STACK(global->monitor->opt_element_stack),
                                         element_names[element]);
}


/* ---------------------------------------------------------------------------------------------- */
static void element_drag_begin(GtkWidget *button, GdkDragContext *context, t_global_monitor *global)
{
    GtkAllocation alloc;
    cairo_surface_t *surface;
    cairo_t *cr;

    /* use a picture of the button as drag icon */
    gtk_widget_get_allocation(button, &alloc);
    surface = gdk_window_create_similar_surface(gtk_widget_get_window(button),
                                                CAIRO_CONTENT_COLOR_ALPHA,
                                                alloc.width, alloc.height);
    cr = cairo_create(surface);
    gtk_widget_draw(button, cr);
    cairo_destroy(cr);

    cairo_surface_set_device_offset(surface, -alloc.width / 2, -alloc.height / 2);
    gtk_drag_set_icon_surface(context, surface);
    cairo_surface_destroy(surface);
}


/* ---------------------------------------------------------------------------------------------- */
static void element_drag_data_get(GtkWidget *button, GdkDragContext *context,
                                  GtkSelectionData *data, guint info, guint time,
                                  t_global_monitor *global)
{
    gint element = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(button), "element"));

    gtk_selection_data_set(data, gtk_selection_data_get_target(data), 8,
                           (const guchar *) element_names[element], strlen(element_names[element]));
}


/* ---------------------------------------------------------------------------------------------- */
static void element_drag_data_received(GtkWidget *box, GdkDragContext *context,
                                       gint x, gint y, GtkSelectionData *data,
                                       guint info, guint time, t_global_monitor *global)
{
    const gchar *name = (const gchar *) gtk_selection_data_get_data(data);
    gint length = gtk_selection_data_get_length(data);
    GtkAllocation box_alloc, alloc;
    gint i, element = -1, pos = 0;

    if (name == NULL || length <= 0)
        return;

    for (i = 0; i < N_ELEMENTS; i++)
    {
        if (strlen(element_names[i]) == (gsize) length && strncmp(name, element_names[i], length) == 0)
            element = i;
    }
    if (element < 0)
        return;

    /* the new position is the number of other buttons left of the drop point */
    gtk_widget_get_allocation(box, &box_alloc);
    for (i = 0; i < N_ELEMENTS; i++)
    {
        if (i == element)
            continue;
        gtk_widget_get_allocation(global->monitor->opt_element_button[i], &alloc);
        if (x > alloc.x - box_alloc.x + alloc.width / 2)
            pos++;
    }

    move_element(global, element, pos);
}


/* ---------------------------------------------------------------------------------------------- */
/* Square tab button showing a symbol with the element name below it,
 * or only the name when symbol is NULL */
static GtkWidget *create_element_button(t_global_monitor *global, gint element,
                                        GtkWidget *group_member,
                                        const gchar *symbol, const gchar *name)
{
    GtkWidget *button, *box, *label;
    gchar *markup;

    button = gtk_radio_button_new_from_widget(group_member != NULL
                                              ? GTK_RADIO_BUTTON(group_member) : NULL);
    gtk_toggle_button_set_mode(GTK_TOGGLE_BUTTON(button), FALSE);
    gtk_widget_set_size_request(button, 48, 48);
    g_object_set_data(G_OBJECT(button), "element", GINT_TO_POINTER(element));
    global->monitor->opt_element_button[element] = button;

    box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    gtk_widget_set_valign(box, GTK_ALIGN_CENTER);
    gtk_container_add(GTK_CONTAINER(button), box);

    if (symbol != NULL)
    {
        label = gtk_label_new(symbol);
        gtk_box_pack_start(GTK_BOX(box), label, FALSE, FALSE, 0);

        label = gtk_label_new(NULL);
        markup = g_markup_printf_escaped("<small>%s</small>", name);
        gtk_label_set_markup(GTK_LABEL(label), markup);
        g_free(markup);
    }
    else
        label = gtk_label_new(name);
    gtk_box_pack_start(GTK_BOX(box), label, FALSE, FALSE, 0);

    gtk_drag_source_set(button, GDK_BUTTON1_MASK, element_targets, G_N_ELEMENTS(element_targets),
                        GDK_ACTION_MOVE);
    g_signal_connect(button, "drag-begin", G_CALLBACK(element_drag_begin), global);
    g_signal_connect(button, "drag-data-get", G_CALLBACK(element_drag_data_get), global);
    g_signal_connect(button, "toggled", G_CALLBACK(element_button_toggled), global);

    return button;
}


/* ---------------------------------------------------------------------------------------------- */
/* Option page of an element, starting with its "Show" check button */
static GtkBox *create_element_page(t_global_monitor *global, gint element, const gchar *show_text)
{
    GtkBox *page;

    page = GTK_BOX(gtk_box_new(GTK_ORIENTATION_VERTICAL, 6));

    global->monitor->opt_show[element] = gtk_check_button_new_with_mnemonic(show_text);
    g_object_set_data(G_OBJECT(global->monitor->opt_show[element]), "element", GINT_TO_POINTER(element));
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(global->monitor->opt_show[element]),
                                 is_element_shown(global, element));
    gtk_box_pack_start(page, global->monitor->opt_show[element], FALSE, FALSE, 0);

    gtk_stack_add_named(GTK_STACK(global->monitor->opt_element_stack), GTK_WIDGET(page),
                        element_names[element]);

    return page;
}


/* ---------------------------------------------------------------------------------------------- */
static void monitor_create_options(XfcePanelPlugin *plugin, t_global_monitor *global)
{
    GtkWidget        *dlg;
    GtkBox           *global_vbox, *net_hbox, *layout_vbox, *page;
    GtkWidget        *frame, *frame_bin, *hint_label;
    GtkWidget        *device_label, *unit_label[SUM], *max_label[SUM];
    GtkWidget        *text_label, *color_label;
    GtkBox           *text_hbox, *color_hbox;
    GtkBox           *bits_hbox;
    GtkBox           *update_hbox;
    GtkBox           *cumulative_hbox;
    GtkWidget        *update_label, *update_unit_label;
    GtkWidget        *digit_label;
    GtkWidget        *group_member = NULL;
    GtkSizeGroup     *sg, *sg_parts;
    gint             i, n_interfaces, element;
    gchar            buffer[BUFSIZ];
    const gchar      *element_symbols[N_ELEMENTS] = {
                        NULL,                       /* title: name only */
                        "\342\206\223",             /* U+2193 downwards arrow */
                        "\342\226\256\342\226\256", /* U+25AE black vertical rectangle */
                        "\342\206\221"              /* U+2191 upwards arrow */
                     };
    const gchar      *element_titles[N_ELEMENTS] = {
                        N_("Title"),
                        N_("Incoming"),
                        N_("Bars"),
                        N_("Outgoing")
                     };
    gchar            *maximum_text_label[] = {
                        N_("Maximum (inco_ming):"),
                        N_("Maximum (o_utgoing):")
                     };

    if (global->opt_dialog != NULL) {
        gtk_window_present (GTK_WINDOW (global->opt_dialog));
        return;
    }

    global->opt_dialog = dlg = xfce_titled_dialog_new_with_mixed_buttons (_("Network Monitor"), NULL,
                                                     GTK_DIALOG_DESTROY_WITH_PARENT,
                                                     "window-close-symbolic", _("_Close"), GTK_RESPONSE_OK,
                                                     "help-browser", _("_Help"), GTK_RESPONSE_HELP,
                                                     NULL);
    g_object_add_weak_pointer (G_OBJECT (global->opt_dialog), (gpointer *) &global->opt_dialog);

    gtk_window_set_icon_name (GTK_WINDOW (dlg), "org.xfce.panel.netload");
    g_signal_connect (dlg, "response", G_CALLBACK (monitor_dialog_response),
                      global);

    global_vbox = GTK_BOX (gtk_box_new(GTK_ORIENTATION_VERTICAL, 6));
    gtk_container_set_border_width (GTK_CONTAINER (global_vbox), 12);
    gtk_box_pack_start(GTK_BOX (gtk_dialog_get_content_area(GTK_DIALOG(dlg))), GTK_WIDGET (global_vbox), TRUE, TRUE, 0);

    sg = gtk_size_group_new(GTK_SIZE_GROUP_HORIZONTAL);
    sg_parts = gtk_size_group_new(GTK_SIZE_GROUP_HORIZONTAL);

    /* General */
    frame = xfce_gtk_frame_box_new(_("General"), &frame_bin);
    gtk_box_pack_start(global_vbox, frame, FALSE, FALSE, 0);

    global->monitor->opt_vbox = GTK_BOX(gtk_box_new(GTK_ORIENTATION_VERTICAL, 6));
    gtk_container_add(GTK_CONTAINER(frame_bin), GTK_WIDGET(global->monitor->opt_vbox));

    /* Network device */
    net_hbox = GTK_BOX(gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12));
    gtk_box_pack_start(GTK_BOX(global->monitor->opt_vbox),
                        GTK_WIDGET(net_hbox), FALSE, FALSE, 0);

    device_label = gtk_label_new_with_mnemonic(_("Network _device:"));
    gtk_label_set_xalign (GTK_LABEL (device_label), 0.0f);
    gtk_widget_set_valign(device_label,GTK_ALIGN_CENTER);
    gtk_box_pack_start(GTK_BOX(net_hbox), GTK_WIDGET(device_label),
                       FALSE, FALSE, 0);

    global->monitor->net_combo = gtk_combo_box_text_new_with_entry();
    n_interfaces = monitor_populate_interface_list(global);
    gtk_label_set_mnemonic_widget(GTK_LABEL(device_label),
                                  global->monitor->net_combo);
    if (gtk_combo_box_get_active(GTK_COMBO_BOX(global->monitor->net_combo)) == -1 &&
        global->monitor->options.network_device[0] != '\0')
    {
        gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(global->monitor->net_combo),
                                       global->monitor->options.network_device);
        gtk_combo_box_set_active(GTK_COMBO_BOX(global->monitor->net_combo), n_interfaces);
    }
    gtk_box_pack_start(GTK_BOX(net_hbox), GTK_WIDGET(global->monitor->net_combo),
                       FALSE, FALSE, 0);

    gtk_size_group_add_widget(sg, device_label);

    /* Update timevalue */
    update_hbox = GTK_BOX(gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12));
    gtk_box_pack_start(GTK_BOX(global->monitor->opt_vbox),
                        GTK_WIDGET(update_hbox), FALSE, FALSE, 0);

    update_label = gtk_label_new_with_mnemonic(_("Update _interval:"));
    gtk_label_set_xalign (GTK_LABEL (update_label), 0.0f);
    gtk_widget_set_valign(update_label, GTK_ALIGN_CENTER);
    gtk_box_pack_start(GTK_BOX(update_hbox), GTK_WIDGET(update_label), FALSE, FALSE, 0);

    global->monitor->update_spinner = gtk_spin_button_new_with_range (0.1, 10.0, 0.05);
    gtk_label_set_mnemonic_widget(GTK_LABEL(update_label),
                                  global->monitor->update_spinner);
    gtk_spin_button_set_digits( GTK_SPIN_BUTTON(global->monitor->update_spinner), 2 );
    gtk_spin_button_set_value( GTK_SPIN_BUTTON(global->monitor->update_spinner),
            global->monitor->options.update_interval / 1000.0 );
    gtk_box_pack_start(GTK_BOX(update_hbox), GTK_WIDGET(global->monitor->update_spinner),
        FALSE, FALSE, 0);

    update_unit_label = gtk_label_new(_("s"));
    gtk_label_set_xalign (GTK_LABEL (update_unit_label), 0.0f);
    gtk_box_pack_start(GTK_BOX(update_hbox), GTK_WIDGET(update_unit_label),
        FALSE, FALSE, 0);

    gtk_size_group_add_widget(sg, update_label);

    /* Number of digits */
    global->monitor->opt_digit_spinner_hbox = GTK_BOX(gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12));
    gtk_box_pack_start(GTK_BOX(global->monitor->opt_vbox),
                        GTK_WIDGET(global->monitor->opt_digit_spinner_hbox), FALSE, FALSE, 0);

    digit_label = gtk_label_new_with_mnemonic(_("_Digits number:"));
    gtk_label_set_xalign(GTK_LABEL(digit_label), 0.0f);
    gtk_widget_set_valign(digit_label, GTK_ALIGN_CENTER);
    gtk_box_pack_start(GTK_BOX(global->monitor->opt_digit_spinner_hbox), GTK_WIDGET(digit_label), FALSE, FALSE, 0);

    global->monitor->opt_digit_spinner = gtk_spin_button_new_with_range(0, 5, 1); // a maximum of five seems reasonable
    gtk_label_set_mnemonic_widget(GTK_LABEL(digit_label),
                                  global->monitor->opt_digit_spinner);
    gtk_spin_button_set_digits(GTK_SPIN_BUTTON(global->monitor->opt_digit_spinner), 0);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(global->monitor->opt_digit_spinner),
                            global->monitor->options.digits );
    gtk_box_pack_start(GTK_BOX(global->monitor->opt_digit_spinner_hbox), GTK_WIDGET(global->monitor->opt_digit_spinner),
        FALSE, FALSE, 0);

    gtk_size_group_add_widget(sg, digit_label);

    /* Show cumulative values */
    cumulative_hbox = GTK_BOX(gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12));
    gtk_box_pack_start(GTK_BOX(global->monitor->opt_vbox),
                       GTK_WIDGET(cumulative_hbox), FALSE, FALSE, 0);

    global->monitor->opt_cumulative =
        gtk_check_button_new_with_mnemonic(_("Show _cumulative values"));
    gtk_box_pack_start(GTK_BOX(cumulative_hbox), GTK_WIDGET(global->monitor->opt_cumulative),
                       FALSE, FALSE, 0);

    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(global->monitor->opt_cumulative),
                                 global->monitor->options.show_cumulative);

    /* Show values as bits */
    bits_hbox = GTK_BOX(gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12));
    gtk_box_pack_start(GTK_BOX(global->monitor->opt_vbox),
                       GTK_WIDGET(bits_hbox), FALSE, FALSE, 0);

    global->monitor->opt_as_bits =
        gtk_check_button_new_with_mnemonic(_("Show values as _bits"));
    gtk_box_pack_start(GTK_BOX(bits_hbox), GTK_WIDGET(global->monitor->opt_as_bits),
                       FALSE, FALSE, 0);

    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(global->monitor->opt_as_bits),
                                 global->monitor->options.values_as_bits);

    global->monitor->opt_short_units = gtk_check_button_new_with_label(_("Use short units"));
    gtk_box_pack_start(GTK_BOX(global->monitor->opt_vbox),
                       global->monitor->opt_short_units, FALSE, FALSE, 0);
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(global->monitor->opt_short_units),
                                 global->monitor->options.use_short_units);
    gtk_widget_set_tooltip_text(global->monitor->opt_short_units,
        _("Use fixed-width compact panel values, such as 2.1K, 22K and 222K. "
          "Tooltips retain full units and the configured precision."));

    /* Panel layout */
    frame = xfce_gtk_frame_box_new(_("Panel layout"), &frame_bin);
    gtk_box_pack_start(global_vbox, frame, FALSE, FALSE, 0);

    layout_vbox = GTK_BOX(gtk_box_new(GTK_ORIENTATION_VERTICAL, 6));
    gtk_container_add(GTK_CONTAINER(frame_bin), GTK_WIDGET(layout_vbox));

    hint_label = gtk_label_new(_("Click an element to edit it. Drag it to change the order in the panel."));
    gtk_label_set_xalign(GTK_LABEL(hint_label), 0.0f);
    gtk_label_set_line_wrap(GTK_LABEL(hint_label), TRUE);
    gtk_label_set_max_width_chars(GTK_LABEL(hint_label), 50);
    gtk_style_context_add_class(gtk_widget_get_style_context(hint_label), GTK_STYLE_CLASS_DIM_LABEL);
    gtk_box_pack_start(layout_vbox, hint_label, FALSE, FALSE, 0);

    global->monitor->opt_element_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_set_halign(global->monitor->opt_element_box, GTK_ALIGN_START);
    gtk_drag_dest_set(global->monitor->opt_element_box, GTK_DEST_DEFAULT_ALL,
                      element_targets, G_N_ELEMENTS(element_targets), GDK_ACTION_MOVE);
    gtk_box_pack_start(layout_vbox, global->monitor->opt_element_box, FALSE, FALSE, 0);

    for (i = 0; i < N_ELEMENTS; i++)
    {
        element = global->monitor->options.order[i];
        group_member = create_element_button(global, element, group_member,
                                             element_symbols[element],
                                             _(element_titles[element]));
        gtk_box_pack_start(GTK_BOX(global->monitor->opt_element_box), group_member,
                           FALSE, FALSE, 0);
    }

    gtk_box_pack_start(layout_vbox, gtk_separator_new(GTK_ORIENTATION_HORIZONTAL),
                       FALSE, FALSE, 0);

    global->monitor->opt_element_stack = gtk_stack_new();
    gtk_box_pack_start(layout_vbox, global->monitor->opt_element_stack, FALSE, FALSE, 0);

    /* Title page */
    page = create_element_page(global, ELEMENT_TITLE, _("_Show title"));

    text_hbox = GTK_BOX(gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12));
    gtk_box_pack_start(page, GTK_WIDGET(text_hbox), FALSE, FALSE, 0);

    text_label = gtk_label_new_with_mnemonic(_("_Text to display:"));
    gtk_label_set_xalign(GTK_LABEL(text_label), 0.0f);
    gtk_widget_set_valign(text_label, GTK_ALIGN_CENTER);
    gtk_box_pack_start(text_hbox, text_label, FALSE, FALSE, 0);
    gtk_size_group_add_widget(sg_parts, text_label);

    global->monitor->opt_entry = gtk_entry_new();
    gtk_entry_set_max_length(GTK_ENTRY(global->monitor->opt_entry),
                             MAX_LENGTH);
    gtk_entry_set_text(GTK_ENTRY(global->monitor->opt_entry),
                       global->monitor->options.label_text);
    gtk_label_set_mnemonic_widget(GTK_LABEL(text_label), global->monitor->opt_entry);
    gtk_box_pack_start(text_hbox, global->monitor->opt_entry, FALSE, FALSE, 0);

    /* Incoming and outgoing pages */
    for (i = 0; i < SUM; i++)
    {
        page = create_element_page(global, i == IN ? ELEMENT_IN : ELEMENT_OUT, _("_Show values"));

        global->monitor->opt_colorize[i] =
            gtk_check_button_new_with_mnemonic(_("_Colorize values"));
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(global->monitor->opt_colorize[i]),
                                     global->monitor->options.colorize_values);
        gtk_box_pack_start(page, global->monitor->opt_colorize[i], FALSE, FALSE, 0);

        color_hbox = GTK_BOX(gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12));
        gtk_box_pack_start(page, GTK_WIDGET(color_hbox), FALSE, FALSE, 0);

        color_label = gtk_label_new_with_mnemonic(_("Co_lor:"));
        gtk_label_set_xalign(GTK_LABEL(color_label), 0.0f);
        gtk_widget_set_valign(color_label, GTK_ALIGN_CENTER);
        gtk_box_pack_start(color_hbox, color_label, FALSE, FALSE, 0);
        gtk_size_group_add_widget(sg_parts, color_label);

        global->monitor->opt_button[i] = gtk_color_button_new_with_rgba(&global->monitor->options.color[i]);
        gtk_label_set_mnemonic_widget(GTK_LABEL(color_label), global->monitor->opt_button[i]);
        gtk_widget_set_tooltip_text(global->monitor->opt_button[i],
                                    _("Used for the bar and for the colorized value"));
        gtk_box_pack_start(color_hbox, global->monitor->opt_button[i], FALSE, FALSE, 0);
    }

    /* Bars page */
    page = create_element_page(global, ELEMENT_BARS, _("_Show bars"));

    global->monitor->max_use_label =
                gtk_check_button_new_with_mnemonic(_("_Automatic maximum"));
    gtk_box_pack_start(page, GTK_WIDGET(global->monitor->max_use_label), FALSE, FALSE, 0);

    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(global->monitor->max_use_label),
                                 global->monitor->options.auto_max);

    /* Input maximum */
    for( i = 0; i < SUM; i++)
    {
        global->monitor->max_hbox[i] = GTK_BOX(gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12));
        gtk_box_pack_start(page, GTK_WIDGET(global->monitor->max_hbox[i]), FALSE, FALSE, 0);

        max_label[i] = gtk_label_new_with_mnemonic(_(maximum_text_label[i]));
        gtk_label_set_xalign (GTK_LABEL (max_label[i]), 0.0f);
        gtk_widget_set_valign(max_label[i], GTK_ALIGN_CENTER);
        gtk_box_pack_start(GTK_BOX(global->monitor->max_hbox[i]), GTK_WIDGET(max_label[i]), FALSE, FALSE, 0);

        global->monitor->max_entry[i] = gtk_entry_new();
        gtk_label_set_mnemonic_widget(GTK_LABEL(max_label[i]),
                                      global->monitor->max_entry[i]);
        gtk_entry_set_max_length(GTK_ENTRY(global->monitor->max_entry[i]), MAX_LENGTH);

        g_snprintf( buffer, BUFSIZ, "%.2f", global->monitor->options.max[i] / 1024.0 );
        gtk_entry_set_text(GTK_ENTRY(global->monitor->max_entry[i]), buffer);

        gtk_entry_set_width_chars(GTK_ENTRY(global->monitor->max_entry[i]), 7);

        gtk_box_pack_start(GTK_BOX(global->monitor->max_hbox[i]), GTK_WIDGET(global->monitor->max_entry[i]),
                       FALSE, FALSE, 0);

        unit_label[i] = gtk_label_new(_("KiB/s"));
        gtk_label_set_xalign (GTK_LABEL (unit_label[i]), 0.0f);
        gtk_box_pack_start(GTK_BOX(global->monitor->max_hbox[i]), GTK_WIDGET(unit_label[i]), FALSE, FALSE, 0);

        gtk_size_group_add_widget(sg_parts, max_label[i]);

        gtk_widget_set_sensitive(GTK_WIDGET(global->monitor->max_hbox[i]),
                                 !(global->monitor->options.auto_max) );

        g_signal_connect(GTK_WIDGET(global->monitor->max_entry[i]), "activate",
            G_CALLBACK(max_label_changed), global);
    }

    gtk_widget_show_all(GTK_WIDGET(global_vbox));

    /* open with the title page */
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(global->monitor->opt_element_button[ELEMENT_TITLE]), TRUE);
    gtk_stack_set_visible_child_name(GTK_STACK(global->monitor->opt_element_stack),
                                     element_names[ELEMENT_TITLE]);
    update_element_widgets(global);

    g_object_unref(sg);
    g_object_unref(sg_parts);

    g_signal_connect(GTK_WIDGET(global->monitor->max_use_label), "toggled",
            G_CALLBACK(max_label_toggled), global);
    for (i = 0; i < SUM; i++)
        g_signal_connect(GTK_WIDGET(global->monitor->opt_colorize[i]), "toggled",
                G_CALLBACK(colorize_values_toggled), global);
    g_signal_connect(GTK_WIDGET(global->monitor->opt_button[IN]), "color-set",
            G_CALLBACK(change_color_in), global);
    g_signal_connect(GTK_WIDGET(global->monitor->opt_button[OUT]), "color-set",
            G_CALLBACK(change_color_out), global);
    for (i = 0; i < N_ELEMENTS; i++)
        g_signal_connect(GTK_WIDGET(global->monitor->opt_show[i]), "toggled",
                G_CALLBACK(show_element_toggled), global);
    g_signal_connect(GTK_WIDGET(global->monitor->opt_entry), "activate",
            G_CALLBACK(label_changed), global);
    g_signal_connect(GTK_WIDGET(global->monitor->opt_element_box), "drag-data-received",
            G_CALLBACK(element_drag_data_received), global);
    g_signal_connect(GTK_WIDGET(global->monitor->opt_cumulative), "toggled",
            G_CALLBACK(cumulative_toggled), global);
    g_signal_connect(GTK_WIDGET(global->monitor->opt_as_bits), "toggled",
            G_CALLBACK(as_bits_toggled), global);
    g_signal_connect(global->monitor->opt_short_units, "toggled",
            G_CALLBACK(short_units_toggled), global);
    g_signal_connect(GTK_WIDGET(global->monitor->opt_digit_spinner), "changed",
            G_CALLBACK(digits_spinner_changed), global);

    gtk_widget_show (dlg);
}


/* ---------------------------------------------------------------------------------------------- */
static void netload_construct (XfcePanelPlugin *plugin)
{
    t_global_monitor *global;

    xfce_textdomain(GETTEXT_PACKAGE, PACKAGE_LOCALE_DIR, "UTF-8");

    global = monitor_new(plugin);

    monitor_read_config (plugin, global);

    g_signal_connect (plugin, "free-data", G_CALLBACK (monitor_free), global);

    g_signal_connect (plugin, "save", G_CALLBACK (monitor_write_config), global);

    xfce_panel_plugin_menu_show_configure (plugin);
    g_signal_connect (plugin, "configure-plugin", G_CALLBACK (monitor_create_options), global);

    xfce_panel_plugin_menu_show_about (plugin);
    g_signal_connect (plugin, "about", G_CALLBACK (monitor_show_about), global);

    g_signal_connect (plugin, "size-changed", G_CALLBACK (monitor_set_size), global);

    g_signal_connect (plugin, "mode-changed", G_CALLBACK (monitor_set_mode), global);

    gtk_container_add(GTK_CONTAINER(plugin), global->ebox);

    run_update( global );
}

XFCE_PANEL_PLUGIN_REGISTER (netload_construct);
