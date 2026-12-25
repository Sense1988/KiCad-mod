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

#ifndef EDITORS_WINDOW_H
#define EDITORS_WINDOW_H

#include <functional>

#include <wx/aui/auibook.h>
#include <wx/frame.h>

#include <frame_type.h>

class EDITOR_HOST;
class EDITOR_TAB_BAR;


/**
 * EDITORS_WINDOW
 *
 * A window showing editors on tabs of its own: the editors of a project (schematic, PCB and
 * drawing sheet) in a window of their own, the symbol and footprint editors in the library
 * editors window.  The window goes away with its last editor.
 */
class EDITORS_WINDOW : public wxFrame
{
public:
    /**
     * @param aTitle is the title of the window.
     */
    explicit EDITORS_WINDOW( const wxString& aTitle );

    ~EDITORS_WINDOW();

    /// @return what shows the editors on the tabs of this window
    EDITOR_HOST* GetEditorHost() const { return m_editorHost; }

    /**
     * Sets what shows an editor of the given type in this window, when another instance of
     * KiCad asks for it (see EditorsWindowShowEditorMessage()).
     */
    void SetShowEditorHandler( std::function<void( FRAME_T )> aHandler )
    {
        m_onShowEditor = std::move( aHandler );
    }

private:
    void onClose( wxCloseEvent& aEvent );

#ifdef __WXMSW__
    WXLRESULT MSWWindowProc( WXUINT nMsg, WXWPARAM wParam, WXLPARAM lParam ) override;
#endif

    wxAuiNotebook*                m_notebook;
    EDITOR_TAB_BAR*               m_tabBar;
    EDITOR_HOST*                  m_editorHost;
    std::function<void( FRAME_T )> m_onShowEditor;
};

#endif // EDITORS_WINDOW_H
