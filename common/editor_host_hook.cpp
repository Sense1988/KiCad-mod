/*
 * This program source code file is part of KiCad, a free EDA CAD application.
 *
 * Copyright The KiCad Developers, see AUTHORS.txt for contributors.
 *
 * This program is free software: you can redistribute it and/or modify it
 * under the terms of the GNU General Public License as published by the
 * Free Software Foundation, either version 3 of the License, or (at your
 * option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include <eda_base_frame.h>
#include <kicommon.h>


/**
 * Storage of the frame show hook, in the library shared by every module.
 *
 * EdaFrameShowHook() is compiled into each module, as the static library of common sources
 * is linked into all of them: taken from eda_base_frame.cpp, the hook would have a copy per
 * module.  The hook is set by the project manager and read by the editors, which live in
 * other modules, so its storage is here in kicommon instead.
 */
KICOMMON_API EDA_FRAME_SHOW_HOOK& EdaFrameSharedShowHook()
{
    static EDA_FRAME_SHOW_HOOK hook;

    return hook;
}
