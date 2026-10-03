Pages and the store
===================

This is a short guide for writing a page or a widget against the store of
this fork. [ARCHITECTURE.md](../ARCHITECTURE.md) has the design and the
reasons; this file only says which piece to use and how.

The store (`GsStore`, `lib/gs-store.h`) holds one record per app, the
result sets of the queries, and the operations as jobs. It is written
only on the main thread, once per frame. A page reads it; it never
changes an app itself.

Lists of apps: `GsQueryView` and `GsResultModel`
---

Use a `GsQueryView` when a page shows the apps a query returns: a
category, a search, the installed apps, the updates, an overview
section. The view watches the query in the store while it is active.
The store loads the result when it is stale, and keeps the installed and
updatable results current after an operation without loading them again.

Give the view a `GsResultModel` and it changes the model's keys by a
keyed diff. Rows of the apps that stay keep their widget, so the list
does not flicker and the scroll position stays. The model stores keys
and makes an item only when GTK asks for one; with
`gs_store_handle_item_func()` the items are the store's handles.

From `src/gs-search-page.c`:

```c
self->model = gs_result_model_new (GS_TYPE_APP_HANDLE,
                                   gs_store_handle_item_func,
                                   g_object_ref (self->store), g_object_unref);
gtk_list_box_bind_model (GTK_LIST_BOX (self->list_box_search),
                         G_LIST_MODEL (self->model),
                         gs_search_page_create_row_cb, self, NULL);

self->view = gs_query_view_new (self->store, self->model, GS_QUERY_PRIORITY_FOCUS);
g_signal_connect (self->view, "changed",
                  G_CALLBACK (gs_search_page_view_changed_cb), self);
```

Then, to show a query:

```c
gs_query_view_set_query (self->view, query, GS_PLUGIN_LIST_APPS_FLAGS_REFINE_AS_NEEDED,
                         gs_search_page_presort_cb, NULL);
gs_query_view_set_active (self->view, TRUE);
```

- A new query is watched before the old one is unwatched, so a result
  both share is not loaded again. A result loaded before is in the model
  at once.
- `GsQueryView::changed` fires when the result, its status or its
  watchers changed. The model has the new keys by then. Read
  `gs_query_view_get_status()` and `gs_query_view_get_result()` there:
  only `GS_RESULT_STATUS_LOADING` is a reason for a spinner. While a
  result is `REFRESHING`, it keeps its old keys.
- The priority says how urgently the result is needed:
  `GS_QUERY_PRIORITY_FOCUS` for the list the user looks at, `VISIBLE` for
  other lists on screen, `BACKGROUND` for the rest. When the page is
  hidden, make the view inactive (the search page) or lower it to
  `BACKGROUND` (the Installed and Updates pages, which stay current).
  The result stays in the store, so showing the page again loads
  nothing unless a source changed.
- The filters (free software, verified developers) are properties of the
  query. A filter change is a new query, not a reload.

A view without a model is for a page that shows the keys another way, for
example split into sections. It reads the result in its `changed`
handler and hands the keys of each section to that section's
`GsResultModel` with `gs_result_model_set_keys()`. The Installed and
overview pages work this way.

When a plain `GListStore` is fine
---

A `GsResultModel` is for keys of apps that come from a query. A plain
`GListStore` is right for anything else:

- items that are not apps, such as the search page's "more results" row
  (`GtkStringObject`s);
- lists built once and not kept current, such as the placeholder tiles a
  category page shows while it loads;
- a list of models, as the search page joins its result model and the
  "more results" row with a `GtkFlattenListModel`.

If the list holds apps and must follow changes in the store, use a view.
Do not copy a result's keys into a `GListStore` and keep it up to date by
hand: that brings back the rebuilds and the flicker the views remove.

One app: `GsAppHandle`
---

Widgets read an app through its handle: one read-only GObject per key,
shared by every widget that shows the app. Its properties notify once per
commit, and only when their value changed. The state, the progress and
the actions it offers are derived from the record and the app's job.

A widget that is given an app binds the handle of its key. From
`src/gs-app-tile.c`:

```c
return gs_store_bind_handle (priv->store, priv->app, &priv->handle,
                             &priv->handle_notify_id,
                             G_CALLBACK (gs_app_tile_handle_notify_cb), self);
```

`gs_store_bind_handle()` does nothing if the handle is already the one of
the app's key, and returns whether it changed. Call it again only when
the widget gets another app; the key of an object does not change. In
`dispose`, drop it with `gs_store_unbind_handle (&handle, &notify_id)`.

In the notify handler, read the handle, not the object:
`gs_app_handle_get_state()`, `gs_app_handle_get_progress()`,
`gs_app_handle_get_record()`. Until the store knows the app, the
`_or_app()` readers return the object's own values, and the handle
notifies once the store learns of it. If a handler only draws the state,
skip `progress` and `actions` with `gs_app_handle_pspec_is_op()`.

Fields that are slow to get
---

A view does not start refines. When it needs fields of an app that a
list does not bring, such as the permissions, the sizes or the reviews,
it watches a need:

```c
gs_store_watch_need (self->store, key, self->app, GS_DETAILS_PAGE_FAST_NEED);
/* ... later, with the same arguments */
gs_store_unwatch_need (self->store, key, GS_DETAILS_PAGE_FAST_NEED);
```

The store refines the app interactively, and again whenever the fields
go stale, until the unwatch. Every watch needs its own unwatch. The
handle notifies `need`, and `gs_app_handle_get_need_status (handle,
flags)` says `NEVER`, `LOADING`, `READY`, `REFRESHING` or `FAILED`. The
details page is the example (`gs_details_page_update_needs()`).

Operations: intents
---

To install, remove or update, post an intent. A page usually calls
`gs_page_install_app()`, `gs_page_remove_app()` or
`gs_page_update_app()`, which post one for it. Code that needs the job's
id posts it directly:

```c
guint64 job_id = gs_store_post_intent_for_apps (self->store, GS_INTENT_UPDATE,
                                                (GsApp * const *) apps->pdata, apps->len);
```

It notes each object as the one its job runs on and returns the id of
the job, or 0 if no app had a key. If every app already has a job, the
store makes none and lists the id in `GsChangeset.refused`. How a job
ended is in the commit's `GsChangeset.ended` (`GsJobEnd`). To cancel,
post `GS_INTENT_CANCEL` with the job's id, as `gs_page_cancel_app()`
does.

Rules
---

- Code in `src/` never writes to a shared `GsApp`. The plugins' objects
  are theirs; a page that needs another value asks the store for it. Only
  objects a page made itself and no store knows, such as placeholders,
  may be changed.
- `GsApp` notifies nothing. Do not connect to `notify` on an app;
  connect to its handle.
- Do not start a load or a refine from a page. Watch a query or a need,
  and let the store decide when to run it.
- Widget state stays in the widget: scroll positions, focus, selection,
  which page is shown. The store holds app state only.
