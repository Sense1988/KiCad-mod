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

#include <editors_window.h>

#include <wx/sizer.h>

#include <bitmaps.h>
#include <build_version.h>
#include <editor_host.h>
#include <editor_host_ipc.h>
#include <editor_tab_bar.h>
#include <widgets/wx_aui_art_providers.h>


EDITORS_WINDOW::EDITORS_WINDOW( const wxString& aTitle ) :
        wxFrame( nullptr, wxID_ANY, aTitle, wxDefaultPosition, wxDefaultSize,
                 wxDEFAULT_FRAME_STYLE ),
        m_notebook( nullptr ),
        m_tabBar( nullptr ),
        m_editorHost( nullptr )
{
    wxIconBundle icons;
    wxIcon       icon;

    icon.CopyFromBitmap( KiBitmap( BITMAPS::icon_kicad_32 ) );
    icons.AddIcon( icon );
    icon.CopyFromBitmap( KiBitmap( BITMAPS::icon_kicad, 48 ) );
    icons.AddIcon( icon );
    SetIcons( icons );

    SetSize( FromDIP( wxSize( 1200, 800 ) ) );
    Centre();

    m_notebook = new wxAuiNotebook( this, wxID_ANY, wxDefaultPosition, wxDefaultSize,
                                    wxAUI_NB_TOP | wxAUI_NB_CLOSE_ON_ALL_TABS | wxAUI_NB_TAB_MOVE
                                            | wxAUI_NB_SCROLL_BUTTONS | wxNO_BORDER );

    m_notebook->SetArtProvider( new WX_AUI_TAB_ART() );

    // The tabs of the notebook stay hidden: they are shown by a bar of their own on the left
    // of the window
    m_notebook->SetTabCtrlHeight( 0 );

    m_tabBar = new EDITOR_TAB_BAR( this, m_notebook );

    wxBoxSizer* sizer = new wxBoxSizer( wxHORIZONTAL );
    sizer->Add( m_tabBar, 0, wxEXPAND );
    sizer->Add( m_notebook, 1, wxEXPAND );
    SetSizer( sizer );

    m_editorHost = new EDITOR_HOST( this, m_notebook );
    m_editorHost->SetTabsChangedHandler( [this]() { m_tabBar->Sync(); } );

    Bind( wxEVT_CLOSE_WINDOW, &EDITORS_WINDOW::onClose, this );
}


EDITORS_WINDOW::~EDITORS_WINDOW()
{
    Unbind( wxEVT_CLOSE_WINDOW, &EDITORS_WINDOW::onClose, this );

    // The editors shown on the tabs are let go of before the notebook goes away
    delete m_editorHost;
}


void EDITORS_WINDOW::onClose( wxCloseEvent& aEvent )
{
    // The window goes away with its editors, which are closed one by one: they may still
    // have changes to save, and the user may refuse to close one of them
    aEvent.Veto();

    CallAfter( [this]()
               {
                   m_editorHost->CloseEditors();
               } );
}


#ifdef __WXMSW__
WXLRESULT EDITORS_WINDOW::MSWWindowProc( WXUINT nMsg, WXWPARAM wParam, WXLPARAM lParam )
{
    if( nMsg == WM_NCACTIVATE && wParam == FALSE && lParam != 0 && m_editorHost
        && m_editorHost->IsEditorWindow( reinterpret_cast<void*>( lParam ) ) )
    {
        // An editor shown on a tab of this window is being activated: the editor is part of
        // this window, which keeps its active title bar
        return TRUE;
    }

    if( nMsg == EditorsWindowShowEditorMessage() )
    {
        // Another instance of KiCad, which lists the projects, asks for an editor of this
        // project
        Raise();

        if( wParam != 0 && m_onShowEditor )
        {
            FRAME_T type = static_cast<FRAME_T>( static_cast<int>( wParam ) - 1 );
            std::function<void( FRAME_T )> handler = m_onShowEditor;

            CallAfter( [handler, type]()
                       {
                           if( handler )
                               handler( type );
                       } );
        }

        return 0;
    }

    return wxFrame::MSWWindowProc( nMsg, wParam, lParam );
}
#endif
