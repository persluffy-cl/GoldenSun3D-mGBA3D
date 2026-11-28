/* Copyright (c) 2013-2015 Jeffrey Pfau
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */
#ifndef GUI_FILE_CHOOSER_H
#define GUI_FILE_CHOOSER_H

#include <mgba-util/common.h>

CXX_GUARD_START

#include <mgba-util/gui.h>

struct VFile;

bool GUISelectFile(struct GUIParams*, char* outPath, size_t outLen, bool (*filterName)(const char* name), bool (*filterContents)(struct VFile*), const char* preselect);

// Optional (set by a frontend): files of one game series listed as a single
// entry, `title`. `member` tells whether a file of the folder belongs to it;
// picking the entry calls `choose`, which asks which file to run and writes
// its path (false: back to the list).
struct GUIFileGroup {
	const char* title;
	bool (*member)(const char* dirPath, const char* name);
	bool (*choose)(struct GUIParams*, const char* dirPath, char* outPath, size_t outLen);
};
extern const struct GUIFileGroup* GUIFileGroupActive;

CXX_GUARD_END

#endif
