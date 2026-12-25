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

#ifndef EDITOR_HOST_IPC_H
#define EDITOR_HOST_IPC_H

#ifdef __WXMSW__
#include <wx/msw/wrapwin.h>
#endif


/**
 * The message by which the project manager asks the editors window of a project, living in
 * another instance of KiCad, to show one of its editors.
 *
 * wParam is the type of the editor (a FRAME_T) plus one, to show it, or zero to only bring
 * the window to the front.
 */
#ifdef __WXMSW__
inline UINT EditorsWindowShowEditorMessage()
{
    static UINT message = ::RegisterWindowMessageW( L"KiCad.EditorsWindow.ShowEditor" );

    return message;
}
#endif

#endif // EDITOR_HOST_IPC_H
