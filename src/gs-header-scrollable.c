/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * Copyright (C) 2026 Jake White
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

/**
 * SECTION:gs-header-scrollable
 * @short_description: A header above a scrollable widget, scrolled as one
 *
 * #GsHeaderScrollable shows #GsHeaderScrollable:header above
 * #GsHeaderScrollable:child and scrolls them as one page. It is meant to be
 * the child of a #GtkScrolledWindow, or of a scrollable which passes its
 * adjustments on, like #AdwClampScrollable.
 *
 * The child must be a #GtkScrollable, typically a #GtkGridView or a
 * #GtkListView. Such a view only creates the widgets of the items it shows
 * when it is the scrollable itself, which it would not be if it was put into
 * a #GtkViewport below the header. Here the child keeps an adjustment of its
 * own, which follows the page's: while the header is shown, the child is
 * scrolled to its start and moves down with the header, and once the header
 * is scrolled out, the child scrolls itself.
 *
 * The margins of the child are part of the scrolled page, so a bottom margin
 * is shown after its last row, rather than always at the bottom of the view.
 *
 * Like a #GtkViewport with #GtkViewport:scroll-to-focus, the page scrolls to
 * show the focused widget.
 */

#include "config.h"

#include <math.h>

#include "gs-header-scrollable.h"

struct _GsHeaderScrollable
{
	GtkWidget		 parent_instance;

	GtkWidget		*header;  /* (owned) (nullable) */
	GtkWidget		*child;  /* (owned) (nullable) */

	GtkAdjustment		*hadjustment;  /* (owned) */
	GtkAdjustment		*vadjustment;  /* (owned) */
	GtkAdjustment		*child_vadjustment;  /* (owned) */
	GtkScrollablePolicy	 hscroll_policy;
	GtkScrollablePolicy	 vscroll_policy;

	/* where the child's margin box starts in the page, from the last
	 * allocation */
	gint			 child_start;
	gboolean		 header_shown;
	gboolean		 child_shown;

	gboolean		 allocating;
	gboolean		 syncing;
	gulong			 focus_handler;
};

static void gs_header_scrollable_scrollable_init (GtkScrollableInterface *iface);

G_DEFINE_TYPE_WITH_CODE (GsHeaderScrollable, gs_header_scrollable, GTK_TYPE_WIDGET,
			 G_IMPLEMENT_INTERFACE (GTK_TYPE_SCROLLABLE, gs_header_scrollable_scrollable_init))

typedef enum {
	PROP_HEADER = 1,
	PROP_CHILD,
	/* Overridden properties */
	PROP_HADJUSTMENT,
	PROP_VADJUSTMENT,
	PROP_HSCROLL_POLICY,
	PROP_VSCROLL_POLICY,
} GsHeaderScrollableProperty;

static GParamSpec *obj_props[PROP_CHILD + 1] = { NULL, };

static void
gs_header_scrollable_scrollable_init (GtkScrollableInterface *iface)
{
}

static gboolean
child_is_shown (GsHeaderScrollable *self)
{
	return self->child != NULL && gtk_widget_get_visible (self->child);
}

/* The value of the child's own adjustment which shows the part of it that is
 * at @value in the page. */
static gdouble
child_value_for (GsHeaderScrollable *self,
		 gdouble             value)
{
	gdouble child_max;

	if (!child_is_shown (self))
		return 0.0;

	child_max = gtk_adjustment_get_upper (self->child_vadjustment) -
		    gtk_adjustment_get_page_size (self->child_vadjustment);

	return CLAMP (value - self->child_start - gtk_widget_get_margin_top (self->child),
		      0.0, MAX (0.0, child_max));
}

static void
vadjustment_value_changed_cb (GtkAdjustment      *adjustment,
			      GsHeaderScrollable *self)
{
	if (self->allocating)
		return;

	self->syncing = TRUE;
	gtk_adjustment_set_value (self->child_vadjustment,
				  child_value_for (self, gtk_adjustment_get_value (adjustment)));
	self->syncing = FALSE;

	gtk_widget_queue_allocate (GTK_WIDGET (self));
}

static void
child_vadjustment_value_changed_cb (GtkAdjustment      *adjustment,
				    GsHeaderScrollable *self)
{
	gdouble child_value = gtk_adjustment_get_value (adjustment);

	if (self->allocating || self->syncing || !child_is_shown (self))
		return;

	/* The child scrolled itself, for example to show its focused item.
	 * Scroll the page along, which also scrolls the header out. */
	if (fabs (child_value - child_value_for (self, gtk_adjustment_get_value (self->vadjustment))) <= 1.0)
		return;

	gtk_adjustment_set_value (self->vadjustment,
				  self->child_start + gtk_widget_get_margin_top (self->child) + child_value);
}

static void
set_adjustment (GsHeaderScrollable  *self,
		GtkAdjustment      **adjustment_ptr,
		GtkAdjustment       *adjustment)
{
	if (adjustment != NULL && adjustment == *adjustment_ptr)
		return;

	if (adjustment == NULL)
		adjustment = gtk_adjustment_new (0.0, 0.0, 0.0, 0.0, 0.0, 0.0);

	if (*adjustment_ptr != NULL)
		g_signal_handlers_disconnect_by_func (*adjustment_ptr, vadjustment_value_changed_cb, self);
	g_set_object (adjustment_ptr, g_object_ref_sink (adjustment));
	g_object_unref (adjustment);

	gtk_widget_queue_allocate (GTK_WIDGET (self));
}

static void
set_vadjustment (GsHeaderScrollable *self,
		 GtkAdjustment      *adjustment)
{
	set_adjustment (self, &self->vadjustment, adjustment);
	g_signal_handlers_disconnect_by_func (self->vadjustment, vadjustment_value_changed_cb, self);
	g_signal_connect (self->vadjustment, "value-changed",
			  G_CALLBACK (vadjustment_value_changed_cb), self);
}

/* Scrolls the page to show the focused widget, as a #GtkViewport does with
 * #GtkViewport:scroll-to-focus. */
static void
focus_widget_changed_cb (GsHeaderScrollable *self)
{
	GtkWidget *focus;
	graphene_rect_t bounds;
	gdouble value, top, bottom, page;

	if ((gtk_widget_get_state_flags (GTK_WIDGET (self)) & GTK_STATE_FLAG_FOCUS_WITHIN) == 0)
		return;

	focus = gtk_root_get_focus (gtk_widget_get_root (GTK_WIDGET (self)));
	if (focus == NULL || !gtk_widget_compute_bounds (focus, GTK_WIDGET (self), &bounds))
		return;

	value = gtk_adjustment_get_value (self->vadjustment);
	page = gtk_widget_get_height (GTK_WIDGET (self));
	top = value + bounds.origin.y;
	bottom = top + bounds.size.height;

	if (top < value)
		value = top;
	else if (bottom > value + page)
		value = MIN (top, bottom - page);

	gtk_adjustment_set_value (self->vadjustment, value);
}

static void
gs_header_scrollable_root (GtkWidget *widget)
{
	GsHeaderScrollable *self = GS_HEADER_SCROLLABLE (widget);

	GTK_WIDGET_CLASS (gs_header_scrollable_parent_class)->root (widget);

	self->focus_handler = g_signal_connect_swapped (gtk_widget_get_root (widget), "notify::focus-widget",
							G_CALLBACK (focus_widget_changed_cb), self);
}

static void
gs_header_scrollable_unroot (GtkWidget *widget)
{
	GsHeaderScrollable *self = GS_HEADER_SCROLLABLE (widget);

	g_clear_signal_handler (&self->focus_handler, gtk_widget_get_root (widget));

	GTK_WIDGET_CLASS (gs_header_scrollable_parent_class)->unroot (widget);
}

static GtkSizeRequestMode
gs_header_scrollable_get_request_mode (GtkWidget *widget)
{
	return GTK_SIZE_REQUEST_HEIGHT_FOR_WIDTH;
}

static void
gs_header_scrollable_measure (GtkWidget      *widget,
			      GtkOrientation  orientation,
			      gint            for_size,
			      gint           *minimum,
			      gint           *natural,
			      gint           *minimum_baseline,
			      gint           *natural_baseline)
{
	GsHeaderScrollable *self = GS_HEADER_SCROLLABLE (widget);
	GtkWidget *children[] = { self->header, self->child };

	*minimum = 0;
	*natural = 0;

	for (gsize i = 0; i < G_N_ELEMENTS (children); i++) {
		gint child_min, child_nat;

		if (children[i] == NULL || !gtk_widget_get_visible (children[i]))
			continue;

		gtk_widget_measure (children[i], orientation,
				    (orientation == GTK_ORIENTATION_VERTICAL) ? for_size : -1,
				    &child_min, &child_nat, NULL, NULL);

		if (orientation == GTK_ORIENTATION_VERTICAL) {
			*minimum += child_min;
			*natural += child_nat;
			continue;
		}

		*minimum = MAX (*minimum, child_min);
		*natural = MAX (*natural, child_nat);
	}
}

static void
allocate_child (GsHeaderScrollable *self,
		gint                width,
		gint                height,
		gdouble             value)
{
	gint margin_top = gtk_widget_get_margin_top (self->child);
	gint margin_bottom = gtk_widget_get_margin_bottom (self->child);
	gdouble child_value = gtk_adjustment_get_value (self->child_vadjustment);
	GskTransform *transform;

	/* The child's content is as high as the view, so that it shows as
	 * much as fits. Its margins are outside of that, in the page. */
	transform = gsk_transform_translate (NULL,
					     &GRAPHENE_POINT_INIT (0, self->child_start + child_value - value));
	gtk_widget_allocate (self->child, width, height + margin_top + margin_bottom, -1, transform);
}

static void
gs_header_scrollable_size_allocate (GtkWidget *widget,
				    gint       width,
				    gint       height,
				    gint       baseline)
{
	GsHeaderScrollable *self = GS_HEADER_SCROLLABLE (widget);
	gint header_height = 0;
	gdouble value = gtk_adjustment_get_value (self->vadjustment);
	gdouble upper;

	self->allocating = TRUE;

	if (self->header != NULL && gtk_widget_get_visible (self->header)) {
		gint header_min, header_nat;

		gtk_widget_measure (self->header, GTK_ORIENTATION_VERTICAL, width,
				    &header_min, &header_nat, NULL, NULL);
		header_height = MAX (header_min, header_nat);
	}

	self->child_start = header_height;
	upper = header_height;

	if (child_is_shown (self)) {
		gdouble child_value;

		/* The child keeps its scroll position when the header height
		 * changes, rather than jumping by the difference */
		allocate_child (self, width, height, value);
		child_value = gtk_adjustment_get_value (self->child_vadjustment);

		upper += gtk_widget_get_margin_top (self->child) +
			 gtk_adjustment_get_upper (self->child_vadjustment) +
			 gtk_widget_get_margin_bottom (self->child);

		/* The child may have scrolled itself, for example to show its
		 * focused item, or clamped its position to fewer items. Its
		 * own position rounds to whole pixels, so ignore a difference
		 * of one. */
		if (fabs (child_value - child_value_for (self, value)) > 1.0)
			value = self->child_start + gtk_widget_get_margin_top (self->child) + child_value;
	}

	value = CLAMP (value, 0.0, MAX (0.0, upper - height));

	gtk_adjustment_configure (self->vadjustment, value, 0.0, upper,
				  height * 0.1, height * 0.9, height);
	gtk_adjustment_configure (self->hadjustment, 0.0, 0.0, width,
				  width * 0.1, width * 0.9, width);

	self->header_shown = header_height > value;
	if (self->header != NULL && gtk_widget_get_visible (self->header)) {
		gtk_widget_allocate (self->header, width, header_height, -1,
				     gsk_transform_translate (NULL, &GRAPHENE_POINT_INIT (0, -value)));
	}

	self->child_shown = FALSE;
	if (child_is_shown (self)) {
		allocate_child (self, width, height, value);
		self->child_shown = self->child_start + gtk_widget_get_margin_top (self->child) < value + height;
	}

	self->allocating = FALSE;
}

static void
gs_header_scrollable_snapshot (GtkWidget   *widget,
			       GtkSnapshot *snapshot)
{
	GsHeaderScrollable *self = GS_HEADER_SCROLLABLE (widget);

	/* Leave out what is scrolled out of view, so that drawing the page
	 * costs only what it shows. */
	if (self->header_shown)
		gtk_widget_snapshot_child (widget, self->header, snapshot);
	if (self->child_shown)
		gtk_widget_snapshot_child (widget, self->child, snapshot);
}

static void
gs_header_scrollable_get_property (GObject    *object,
				   guint       prop_id,
				   GValue     *value,
				   GParamSpec *pspec)
{
	GsHeaderScrollable *self = GS_HEADER_SCROLLABLE (object);

	switch ((GsHeaderScrollableProperty) prop_id) {
	case PROP_HEADER:
		g_value_set_object (value, self->header);
		break;
	case PROP_CHILD:
		g_value_set_object (value, self->child);
		break;
	case PROP_HADJUSTMENT:
		g_value_set_object (value, self->hadjustment);
		break;
	case PROP_VADJUSTMENT:
		g_value_set_object (value, self->vadjustment);
		break;
	case PROP_HSCROLL_POLICY:
		g_value_set_enum (value, self->hscroll_policy);
		break;
	case PROP_VSCROLL_POLICY:
		g_value_set_enum (value, self->vscroll_policy);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
		break;
	}
}

static void
gs_header_scrollable_set_property (GObject      *object,
				   guint         prop_id,
				   const GValue *value,
				   GParamSpec   *pspec)
{
	GsHeaderScrollable *self = GS_HEADER_SCROLLABLE (object);

	switch ((GsHeaderScrollableProperty) prop_id) {
	case PROP_HEADER:
		gs_header_scrollable_set_header (self, g_value_get_object (value));
		break;
	case PROP_CHILD:
		gs_header_scrollable_set_child (self, g_value_get_object (value));
		break;
	case PROP_HADJUSTMENT:
		set_adjustment (self, &self->hadjustment, g_value_get_object (value));
		break;
	case PROP_VADJUSTMENT:
		set_vadjustment (self, g_value_get_object (value));
		break;
	case PROP_HSCROLL_POLICY:
		if (self->hscroll_policy == (GtkScrollablePolicy) g_value_get_enum (value))
			break;
		self->hscroll_policy = g_value_get_enum (value);
		gtk_widget_queue_resize (GTK_WIDGET (self));
		g_object_notify_by_pspec (object, pspec);
		break;
	case PROP_VSCROLL_POLICY:
		if (self->vscroll_policy == (GtkScrollablePolicy) g_value_get_enum (value))
			break;
		self->vscroll_policy = g_value_get_enum (value);
		gtk_widget_queue_resize (GTK_WIDGET (self));
		g_object_notify_by_pspec (object, pspec);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
		break;
	}
}

static void
gs_header_scrollable_dispose (GObject *object)
{
	GsHeaderScrollable *self = GS_HEADER_SCROLLABLE (object);

	g_clear_pointer (&self->header, gtk_widget_unparent);
	g_clear_pointer (&self->child, gtk_widget_unparent);

	if (self->vadjustment != NULL)
		g_signal_handlers_disconnect_by_func (self->vadjustment, vadjustment_value_changed_cb, self);
	if (self->child_vadjustment != NULL)
		g_signal_handlers_disconnect_by_func (self->child_vadjustment, child_vadjustment_value_changed_cb, self);

	g_clear_object (&self->hadjustment);
	g_clear_object (&self->vadjustment);
	g_clear_object (&self->child_vadjustment);

	G_OBJECT_CLASS (gs_header_scrollable_parent_class)->dispose (object);
}

static void
gs_header_scrollable_class_init (GsHeaderScrollableClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS (klass);
	GtkWidgetClass *widget_class = GTK_WIDGET_CLASS (klass);

	object_class->get_property = gs_header_scrollable_get_property;
	object_class->set_property = gs_header_scrollable_set_property;
	object_class->dispose = gs_header_scrollable_dispose;

	widget_class->root = gs_header_scrollable_root;
	widget_class->unroot = gs_header_scrollable_unroot;
	widget_class->get_request_mode = gs_header_scrollable_get_request_mode;
	widget_class->measure = gs_header_scrollable_measure;
	widget_class->size_allocate = gs_header_scrollable_size_allocate;
	widget_class->snapshot = gs_header_scrollable_snapshot;

	/**
	 * GsHeaderScrollable:header: (nullable)
	 *
	 * The widget shown above the child, scrolled with it.
	 *
	 * Since: 51
	 */
	obj_props[PROP_HEADER] =
		g_param_spec_object ("header", NULL, NULL,
				     GTK_TYPE_WIDGET,
				     G_PARAM_READWRITE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);

	/**
	 * GsHeaderScrollable:child: (nullable)
	 *
	 * The scrollable widget shown below the header.
	 *
	 * Since: 51
	 */
	obj_props[PROP_CHILD] =
		g_param_spec_object ("child", NULL, NULL,
				     GTK_TYPE_SCROLLABLE,
				     G_PARAM_READWRITE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);

	g_object_class_install_properties (object_class, G_N_ELEMENTS (obj_props), obj_props);

	g_object_class_override_property (object_class, PROP_HADJUSTMENT, "hadjustment");
	g_object_class_override_property (object_class, PROP_VADJUSTMENT, "vadjustment");
	g_object_class_override_property (object_class, PROP_HSCROLL_POLICY, "hscroll-policy");
	g_object_class_override_property (object_class, PROP_VSCROLL_POLICY, "vscroll-policy");
}

static void
gs_header_scrollable_init (GsHeaderScrollable *self)
{
	gtk_widget_set_overflow (GTK_WIDGET (self), GTK_OVERFLOW_HIDDEN);

	set_adjustment (self, &self->hadjustment, NULL);
	set_vadjustment (self, NULL);

	self->child_vadjustment = g_object_ref_sink (gtk_adjustment_new (0.0, 0.0, 0.0, 0.0, 0.0, 0.0));
	g_signal_connect (self->child_vadjustment, "value-changed",
			  G_CALLBACK (child_vadjustment_value_changed_cb), self);
}

/**
 * gs_header_scrollable_new:
 *
 * Create a new #GsHeaderScrollable.
 *
 * Returns: (transfer full): a new #GsHeaderScrollable
 * Since: 51
 */
GtkWidget *
gs_header_scrollable_new (void)
{
	return g_object_new (GS_TYPE_HEADER_SCROLLABLE, NULL);
}

/**
 * gs_header_scrollable_get_header:
 * @self: a #GsHeaderScrollable
 *
 * Get the value of #GsHeaderScrollable:header.
 *
 * Returns: (nullable) (transfer none): the header
 * Since: 51
 */
GtkWidget *
gs_header_scrollable_get_header (GsHeaderScrollable *self)
{
	g_return_val_if_fail (GS_IS_HEADER_SCROLLABLE (self), NULL);

	return self->header;
}

/**
 * gs_header_scrollable_set_header:
 * @self: a #GsHeaderScrollable
 * @header: (nullable) (transfer none): the new header
 *
 * Set the value of #GsHeaderScrollable:header.
 *
 * Since: 51
 */
void
gs_header_scrollable_set_header (GsHeaderScrollable *self,
				 GtkWidget          *header)
{
	g_return_if_fail (GS_IS_HEADER_SCROLLABLE (self));
	g_return_if_fail (header == NULL || GTK_IS_WIDGET (header));

	if (self->header == header)
		return;

	g_clear_pointer (&self->header, gtk_widget_unparent);

	if (header != NULL) {
		self->header = header;
		gtk_widget_insert_after (header, GTK_WIDGET (self), NULL);
	}

	g_object_notify_by_pspec (G_OBJECT (self), obj_props[PROP_HEADER]);
}

/**
 * gs_header_scrollable_get_child:
 * @self: a #GsHeaderScrollable
 *
 * Get the value of #GsHeaderScrollable:child.
 *
 * Returns: (nullable) (transfer none): the child
 * Since: 51
 */
GtkWidget *
gs_header_scrollable_get_child (GsHeaderScrollable *self)
{
	g_return_val_if_fail (GS_IS_HEADER_SCROLLABLE (self), NULL);

	return self->child;
}

/**
 * gs_header_scrollable_set_child:
 * @self: a #GsHeaderScrollable
 * @child: (nullable) (transfer none): the new child, a #GtkScrollable
 *
 * Set the value of #GsHeaderScrollable:child.
 *
 * Since: 51
 */
void
gs_header_scrollable_set_child (GsHeaderScrollable *self,
				GtkWidget          *child)
{
	g_return_if_fail (GS_IS_HEADER_SCROLLABLE (self));
	g_return_if_fail (child == NULL || GTK_IS_SCROLLABLE (child));

	if (self->child == child)
		return;

	if (self->child != NULL)
		gtk_scrollable_set_vadjustment (GTK_SCROLLABLE (self->child), NULL);
	g_clear_pointer (&self->child, gtk_widget_unparent);

	if (child != NULL) {
		self->child = child;
		gtk_widget_insert_before (child, GTK_WIDGET (self), NULL);
		gtk_scrollable_set_vadjustment (GTK_SCROLLABLE (child), self->child_vadjustment);
	}

	g_object_notify_by_pspec (G_OBJECT (self), obj_props[PROP_CHILD]);
}
