# flow-replay: replays the store's message log of a flow's trace through
# gs_reduce() and checks the records' invariants (see flow-replay.c).
executable('flow-replay', 'flow-replay.c',
  dependencies : [libgnomesoftware_dep, json_glib],
  c_args : ['-DG_LOG_DOMAIN="flow-replay"'],
  install : false,
)
