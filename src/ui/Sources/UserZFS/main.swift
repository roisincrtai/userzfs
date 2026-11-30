// main.swift — UserZFS entry point.
//
// Launched with `--start-userzfs CONFIG`, this process is the app's daemon
// subprocess: it runs start_userzfs() and exits. Otherwise it is the app.

import UserZFSKit

DaemonEntry.runIfRequested()
UserZFSApp.main()
