#pragma once

/* This build's version.  Bump it for every release; the GitHub tag must be
 * v<CS_VERSION> and the release ZIP CrimsonSkies-PS5-<CS_VERSION>.zip. */
#ifndef CS_VERSION
#define CS_VERSION "1.0.0"
#endif

/* Start the PS5 auto-updater.  It checks for a newer signed GitHub release once
 * at startup, in a detached thread, and installs it for the next start.
 * CS_UPDATE=0 in /data/crimsonskies-ps5/env.txt turns it off. */
void ps5_update_start(void);
