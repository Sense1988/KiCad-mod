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

#include <editor_host.h>

#include <algorithm>

#include <kiway_player.h>

namespace
{
// The editor windows follow their page on size and move events already: the timer catches
// what these events miss, and keeps the tab titles up to date
constexpr int EDITOR_SYNC_INTERVAL_MS = 250;
} // namespace


EDITOR_HOST::EDITOR_HOST( wxFrame* aHost, wxAuiNotebook* aNotebook ) :
        m_host( aHost ),
        m_notebook( aNotebook ),
        m_currentPage( nullptr ),
        m_previousPage( nullptr ),
        m_removing( false )
{
    int selection = m_notebook->GetSelection();

    if( selection != wxNOT_FOUND )
        m_currentPage = m_notebook->GetPage( selection );

    m_timer.SetOwner( this );
    Bind( wxEVT_TIMER, &EDITOR_HOST::onTimer, this );

    m_notebook->Bind( wxEVT_AUINOTEBOOK_PAGE_CHANGED, &EDITOR_HOST::onNotebookPageChanged, this );
    m_notebook->Bind( wxEVT_AUINOTEBOOK_PAGE_CLOSE, &EDITOR_HOST::onNotebookPageClose, this );
    m_host->Bind( wxEVT_MOVE, &EDITOR_HOST::onHostMoved, this );
}


EDITOR_HOST::~EDITOR_HOST()
{
    m_timer.Stop();

    Unbind( wxEVT_TIMER, &EDITOR_HOST::onTimer, this );

    if( m_notebook )
    {
        m_notebook->Unbind( wxEVT_AUINOTEBOOK_PAGE_CHANGED, &EDITOR_HOST::onNotebookPageChanged,
                            this );
        m_notebook->Unbind( wxEVT_AUINOTEBOOK_PAGE_CLOSE, &EDITOR_HOST::onNotebookPageClose,
                            this );
    }

    if( m_host )
        m_host->Unbind( wxEVT_MOVE, &EDITOR_HOST::onHostMoved, this );

    for( EDITOR_TAB* tab : m_tabs )
        tab->DetachEditor();
}


bool EDITOR_HOST::CanHostEditors()
{
#ifdef __WXMSW__
    return true;
#else
    return false;
#endif
}


void EDITOR_HOST::PurgeGoneEditors()
{
    // Tabs of editors which are gone are removed right away: the next editor of the same
    // kind may be shown before their removal is due, and the window of the host may go away
    // with its last editor
    for( EDITOR_TAB* gone : std::vector<EDITOR_TAB*>( m_tabs ) )
    {
        if( !gone->GetEditor() )
            removeTab( gone );
    }
}


bool EDITOR_HOST::ShowEditor( KIWAY_PLAYER* aEditor )
{
    if( !aEditor || m_removing )
        return false;

    // A tab of an editor which is gone is removed when the editor was destroyed
    EDITOR_TAB* tab = FindTab( aEditor );

    if( !tab )
    {
        tab = new EDITOR_TAB( m_notebook, aEditor, m_host,
                              [this]( EDITOR_TAB* aGone ) { removeTab( aGone ); } );

        m_tabs.push_back( tab );

        // Selecting the page shows the editor on it
        m_notebook->AddPage( tab, aEditor->GetTitle(), true );
        updateTabBar();
    }

    if( !tab->ShowEditor() )
    {
        // The editor is a window of its own: it gets no tab
        removeTab( tab );
        return false;
    }

    ActivateEditor( aEditor );

    if( !m_timer.IsRunning() )
        m_timer.Start( EDITOR_SYNC_INTERVAL_MS );

    return true;
}


void EDITOR_HOST::ActivateEditor( KIWAY_PLAYER* aEditor )
{
    EDITOR_TAB* tab = FindTab( aEditor );

    if( !tab )
        return;

    int index = m_notebook->FindPage( tab );

    if( index == wxNOT_FOUND )
        return;

    if( m_notebook->GetSelection() == index )
        SyncEditors();
    else
        m_notebook->SetSelection( index );
}


bool EDITOR_HOST::IsEditorWindow( void* aHandle ) const
{
    for( EDITOR_TAB* tab : m_tabs )
    {
        if( tab->IsEditorWindow( aHandle ) )
            return true;
    }

    return false;
}


KIWAY_PLAYER* EDITOR_HOST::GetActiveEditor() const
{
    EDITOR_TAB* tab = GetSelectedTab();

    return tab ? tab->GetEditor() : nullptr;
}


void EDITOR_HOST::CloseEditors()
{
    for( EDITOR_TAB* tab : std::vector<EDITOR_TAB*>( m_tabs ) )
    {
        KIWAY_PLAYER* editor = tab->GetEditor();

        // Closing may be refused
        if( editor && !editor->Close( false ) )
            return;
    }
}


void EDITOR_HOST::SyncEditors()
{
    EDITOR_TAB* selected = GetSelectedTab();
    bool        titlesChanged = false;

    for( EDITOR_TAB* tab : m_tabs )
    {
        KIWAY_PLAYER* editor = tab->GetEditor();

        if( !editor )
            continue;

        if( tab == selected )
            tab->ShowEditor();
        else
            tab->HideEditor();

        int index = m_notebook->FindPage( tab );

        if( index != wxNOT_FOUND )
        {
            // The tab tells which document is edited, and whether it is modified; the editor
            // it is edited in ends the title, so that the tabs of the same document in two
            // editors are told apart
            wxString title = editor->GetTitle();

            if( m_notebook->GetPageText( index ) != title )
            {
                m_notebook->SetPageText( index, title );
                titlesChanged = true;
            }
        }
    }

    if( titlesChanged && m_onTabsChanged )
        m_onTabsChanged();
}


void EDITOR_HOST::FocusActiveEditor()
{
    if( EDITOR_TAB* tab = GetSelectedTab() )
        tab->FocusEditor();
}


EDITOR_TAB* EDITOR_HOST::FindTab( const KIWAY_PLAYER* aEditor ) const
{
    for( EDITOR_TAB* tab : m_tabs )
    {
        if( tab->GetEditor() == aEditor )
            return tab;
    }

    return nullptr;
}


EDITOR_TAB* EDITOR_HOST::GetSelectedTab() const
{
    int selection = m_notebook->GetSelection();

    if( selection == wxNOT_FOUND )
        return nullptr;

    return dynamic_cast<EDITOR_TAB*>( m_notebook->GetPage( selection ) );
}


void EDITOR_HOST::removeTab( EDITOR_TAB* aTab )
{
    auto it = std::find( m_tabs.begin(), m_tabs.end(), aTab );

    if( it == m_tabs.end() )
        return;

    int index = m_notebook->FindPage( aTab );

    bool isSelected = index != wxNOT_FOUND
                      && m_notebook->GetSelection() == index;

    m_removing = true;

    m_tabs.erase( it );
    aTab->DetachEditor();

    if( isSelected && m_previousPage && m_notebook->FindPage( m_previousPage ) != wxNOT_FOUND )
    {
        // Back to the page the editor was opened from
        m_notebook->SetSelection( m_notebook->FindPage( m_previousPage ) );
    }

    if( index != wxNOT_FOUND )
        m_notebook->DeletePage( index );    // deletes aTab

    updateTabBar();

    if( m_tabs.empty() )
    {
        m_timer.Stop();

        // The handler may destroy this host: nothing of it is used afterwards
        std::function<void()> onEmpty = std::move( m_onEmpty );

        m_removing = false;

        if( onEmpty )
            onEmpty();

        return;
    }

    m_removing = false;

    SyncEditors();
}


void EDITOR_HOST::updateTabBar()
{
    // The tabs of the notebook stay hidden: the tabs of the editors are listed by the bar on
    // the left of the host window
    m_notebook->SetTabCtrlHeight( 0 );

    if( m_onTabsChanged )
        m_onTabsChanged();
}


void EDITOR_HOST::onNotebookPageChanged( wxAuiNotebookEvent& aEvent )
{
    int selection = m_notebook->GetSelection();

    wxWindow* page = selection == wxNOT_FOUND ? nullptr : m_notebook->GetPage( selection );

    if( page != m_currentPage )
    {
        m_previousPage = m_currentPage;
        m_currentPage = page;
    }

    SyncEditors();

    // The selected editor takes the keyboard shortcuts
    FocusActiveEditor();

    aEvent.Skip();
}


void EDITOR_HOST::onNotebookPageClose( wxAuiNotebookEvent& aEvent )
{
    EDITOR_TAB* tab = dynamic_cast<EDITOR_TAB*>( m_notebook->GetPage( aEvent.GetSelection() ) );

    if( !tab )
    {
        aEvent.Skip();
        return;
    }

    // The tab goes away with its editor, which may refuse to close
    aEvent.Veto();
    tab->RequestClose();
}


void EDITOR_HOST::onTimer( wxTimerEvent& aEvent )
{
    SyncEditors();
}


void EDITOR_HOST::onHostMoved( wxMoveEvent& aEvent )
{
    SyncEditors();
    aEvent.Skip();
}
