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

#ifndef EDITOR_HOST_H
#define EDITOR_HOST_H

#include <functional>
#include <vector>

#include <wx/aui/auibook.h>
#include <wx/event.h>
#include <wx/frame.h>
#include <wx/timer.h>

#include <frame_type.h>

#include "editor_tab.h"

class KIWAY_PLAYER;


/**
 * EDITOR_HOST
 *
 * Shows editors on tabs of a notebook: the schematic, board and drawing sheet editors on the
 * notebook of the project manager, the symbol and footprint editors on the one of the library
 * editors window.
 *
 * There is one tab per kind of editor.  The editor windows are kept over their tab page and
 * follow the notebook selection, see EDITOR_TAB.  On platforms where an editor cannot be shown
 * over a page, it is a window of its own and gets no tab.
 */
class EDITOR_HOST : public wxEvtHandler
{
public:
    /**
     * @param aHost is the window the editors are shown in.
     * @param aNotebook is the notebook the editors are shown on.
     */
    EDITOR_HOST( wxFrame* aHost, wxAuiNotebook* aNotebook );

    ~EDITOR_HOST();

    /// @return true if editors can be shown on tabs on this platform
    static bool CanHostEditors();

    /**
     * Show the editor on its tab, and select the tab.
     *
     * @return true if the editor is shown inside the host window.
     */
    bool ShowEditor( KIWAY_PLAYER* aEditor );

    /// Select the tab of the editor, if it has one
    void ActivateEditor( KIWAY_PLAYER* aEditor );

    /**
     * Remove the tabs of editors which are gone right away, instead of when their removal is
     * due.  The last one removed makes the window of the host go away, see SetEmptyHandler().
     */
    void PurgeGoneEditors();

    /// @return the editor whose tab is selected, or nullptr.
    KIWAY_PLAYER* GetActiveEditor() const;

    /// Give the keyboard focus to the editor whose tab is selected
    void FocusActiveEditor();

    /// @return true if an editor is shown on a tab
    bool HasEditors() const { return !m_tabs.empty(); }

    /// @return true if aHandle is the window of one of the editors shown on a tab
    bool IsEditorWindow( void* aHandle ) const;

    /// Close every editor, as the close button of the window does.  Stops at the first editor
    /// which refuses to close
    void CloseEditors();

    /**
     * Makes the editor windows follow their tab page: position, visibility and tab title.
     */
    void SyncEditors();

    /// Called once the last editor tab is gone
    void SetEmptyHandler( std::function<void()> aHandler ) { m_onEmpty = std::move( aHandler ); }

    /**
     * Sets what lists the tabs of the editors: called when the tabs to show change, a tab is
     * added, removed or renamed.
     */
    void SetTabsChangedHandler( std::function<void()> aHandler )
    {
        m_onTabsChanged = std::move( aHandler );
    }

private:
    EDITOR_TAB* FindTab( const KIWAY_PLAYER* aEditor ) const;
    EDITOR_TAB* GetSelectedTab() const;
    void removeTab( EDITOR_TAB* aTab );
    void updateTabBar();

    void onNotebookPageChanged( wxAuiNotebookEvent& aEvent );
    void onNotebookPageClose( wxAuiNotebookEvent& aEvent );
    void onTimer( wxTimerEvent& aEvent );
    void onHostMoved( wxMoveEvent& aEvent );

    wxFrame*                 m_host;
    wxAuiNotebook*           m_notebook;
    std::vector<EDITOR_TAB*> m_tabs;
    wxTimer                  m_timer;
    wxWindow*                m_currentPage;  ///< Notebook page which is selected
    wxWindow*                m_previousPage; ///< Notebook page which was selected before
    bool                     m_removing;
    std::function<void()>    m_onEmpty;
    std::function<void()>    m_onTabsChanged;
};

#endif // EDITOR_HOST_H
