// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright The Music Player Daemon Project

#pragma once

class ServerSocket;

extern const struct AudioOutputPlugin snapcast_daemon_output_plugin;

/**
 * Tells the "snapcast_daemon" outputs where this MPD listens: their
 * default "mpd_address".  Call it after the listener is open and
 * before the outputs are configured.  Without it (e.g. in
 * test/run_output), the default is "localhost".
 */
void
SnapcastDaemonOutputSetListener(const ServerSocket &listener) noexcept;
