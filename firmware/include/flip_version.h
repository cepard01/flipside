/*
 * flip_version.h - FLIPSIDE release version (single source: /VERSION)
 *
 * Semantic Versioning 2.0.0. Pre-1.0: the public surface (editor
 * protocol, preset/backup formats, panel UX) may still change.
 * The -alpha.N suffix means emulator-proven only: no build has
 * been flashed or proven on real hardware yet. See
 * docs/releasing.md and CHANGELOG.md at the repo root.
 * Keep in sync with /VERSION and the editor: the editor test
 * suite fails on drift.
 *
 * License: GPL-3.0-only (see LICENSE)
 */
#ifndef FLIP_VERSION_H
#define FLIP_VERSION_H

#define FLIP_VERSION_MAJOR 0
#define FLIP_VERSION_MINOR 9
#define FLIP_VERSION_PATCH 0
#define FLIP_VERSION_PRERELEASE "alpha.1"
#define FLIP_VERSION_STRING "0.9.0-alpha.1"
#define FLIP_VERSION_TAG "v" FLIP_VERSION_STRING

#endif /* FLIP_VERSION_H */
