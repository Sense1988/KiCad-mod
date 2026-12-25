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

#include <editor_tab.h>

#include <wx/aui/framemanager.h>
#include <wx/dialog.h>
#include <wx/settings.h>
#include <wx/window.h>

#include <macros.h>
#include <kiway_player.h>

#ifdef __WXMSW__
#include <wx/msw/wrapwin.h>
#include <commctrl.h>
#include <dwmapi.h>
#endif

#ifdef __WXMSW__
namespace
{
// Values of the DWM attributes introduced with Windows 11, which are missing from
// older SDK headers
constexpr DWORD    DWM_ATTR_CORNER_PREFERENCE = 33;
constexpr DWORD    DWM_ATTR_BORDER_COLOR       = 34;
constexpr int      DWM_CORNER_DONOTROUND       = 1;
constexpr COLORREF DWM_COLOR_NONE              = 0xFFFFFFFF;


/**
 * Window procedure of the editor window: the editor is a guest of its host, takes the
 * place of its tab page, and is neither moved, sized, minimized nor maximized on its own.
 */
LRESULT CALLBACK editorSubclassProc( HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam,
                                     UINT_PTR WXUNUSED( idSubclass ), DWORD_PTR refData )
{
    EDITOR_TAB* tab = reinterpret_cast<EDITOR_TAB*>( refData );

    switch( msg )
    {
    case WM_WINDOWPOSCHANGING:
        tab->ClampWindowPos( reinterpret_cast<WINDOWPOS*>( lParam ) );
        break;

    case WM_WINDOWPOSCHANGED:
        tab->FollowPage();
        break;

    case WM_SIZE:
        tab->applyWindowRegion();
        break;

    case WM_NCACTIVATE:
        // The editor is part of its host: the title bar of the host says which window is
        // active, and follows the activation of the editor
        tab->ForwardActivation( wParam != FALSE, reinterpret_cast<void*>( lParam ) );
        break;

    case WM_GETMINMAXINFO:
    {
        // The editor takes the size of its page, however small
        MINMAXINFO* info = reinterpret_cast<MINMAXINFO*>( lParam );
        info->ptMinTrackSize.x = 0;
        info->ptMinTrackSize.y = 0;
        return 0;
    }

    case WM_SYSCOMMAND:
        switch( wParam & 0xFFF0 )
        {
        case SC_MOVE:
        case SC_SIZE:
        case SC_MINIMIZE:
        case SC_MAXIMIZE:
            return 0;

        default:
            break;
        }
        break;

    default:
        break;
    }

    return DefSubclassProc( hwnd, msg, wParam, lParam );
}
} // namespace
#endif


EDITOR_TAB::EDITOR_TAB( wxWindow* aParent, KIWAY_PLAYER* aEditor, wxWindow* aHost,
                        std::function<void( EDITOR_TAB* )> aOnEditorGone ) :
        wxPanel( aParent, wxID_ANY, wxDefaultPosition, wxDefaultSize,
                 wxFULL_REPAINT_ON_RESIZE | wxCLIP_CHILDREN | wxCLIP_SIBLINGS ),
        m_editor( aEditor ),
        m_host( aHost ),
        m_embedded( false ),
        m_shown( false ),
        m_layouting( false ),
        m_onEditorGone( std::move( aOnEditorGone ) )
#ifdef __WXMSW__
        , m_style( 0 )
        , m_extendedStyle( 0 )
        , m_owner( 0 )
#endif
{
    SetBackgroundColour( wxSystemSettings::GetColour( wxSYS_COLOUR_APPWORKSPACE ) );

    Bind( wxEVT_SIZE, &EDITOR_TAB::onSize, this );
    Bind( wxEVT_MOVE, &EDITOR_TAB::onMove, this );

    // The tab goes away with its editor
    m_editor->Bind( wxEVT_DESTROY, &EDITOR_TAB::onEditorDestroyed, this );
}


EDITOR_TAB::~EDITOR_TAB()
{
    DetachEditor();
}


bool EDITOR_TAB::ShowEditor()
{
#ifdef __WXMSW__
    if( !m_editor || !editorHandle() )
        return false;

    // Asked again by the periodic sync: the editor already covers its page.  Laying it out
    // again every time would make its toolbars and panes flicker
    if( m_embedded && m_shown && isOverPage() )
        return true;

    if( !m_embedded && !embedEditor() )
        return false;

    LayoutEditor();

    if( !m_shown )
    {
        // Shown without being activated: which editor has the keyboard focus follows from
        // the selected tab
        ::ShowWindow( static_cast<HWND>( editorHandle() ), SW_SHOWNA );
        setEditorWindowsShown( true );

        // The window took its size while it was hidden, and a hidden frame lays its children
        // out neither then nor when it is shown: its status bar stays where it was created.
        // wx lays a frame out on a size message only once it considers it shown, which this
        // frame is not yet: wxFrame::Show() runs after this.  The size message is therefore
        // sent once the showing is over
        wxWindow* editor = m_editor;
        editor->CallAfter( [editor]()
                           {
                               if( !editor || !editor->GetHandle() )
                                   return;

                               HWND editorHwnd = static_cast<HWND>( editor->GetHandle() );

                               if( !::IsWindow( editorHwnd ) )
                                   return;

                               RECT client;
                               ::GetClientRect( editorHwnd, &client );
                               ::SendMessage( editorHwnd, WM_SIZE, SIZE_RESTORED,
                                              MAKELPARAM( client.right, client.bottom ) );
                           } );

        m_shown = true;
        m_editor->SetHiddenInHost( false );
    }

    return true;
#else
    return false;
#endif
}


void EDITOR_TAB::HideEditor()
{
#ifdef __WXMSW__
    if( !m_embedded || !m_shown || !m_editor || !editorHandle() )
        return;

    // Hidden behind the back of wxWidgets, see the header
    ::ShowWindow( static_cast<HWND>( editorHandle() ), SW_HIDE );
    setEditorWindowsShown( false );

    m_shown = false;
    m_editor->SetHiddenInHost( true );
#endif
}


void EDITOR_TAB::LayoutEditor()
{
#ifdef __WXMSW__
    if( !m_embedded || !m_editor || !editorHandle() || isOverPage() )
        return;

    const wxRect rect = GetPageRect();

    // Positions the editor window itself: the window procedure lets that be
    m_layouting = true;
    ::SetWindowPos( static_cast<HWND>( editorHandle() ), nullptr, rect.GetX(), rect.GetY(),
                    rect.GetWidth(), rect.GetHeight(), SWP_NOZORDER | SWP_NOACTIVATE );
    m_layouting = false;
#endif
}


void EDITOR_TAB::FocusEditor()
{
    if( !m_editor || !m_shown )
        return;

    // The canvas takes the keyboard shortcuts
    if( wxWindow* canvas = m_editor->GetToolCanvas() )
        canvas->SetFocus();
    else
        m_editor->SetFocus();
}


void EDITOR_TAB::RequestClose()
{
    // Closing may be refused: the tab only goes away with the editor
    CallAfter( [this]()
               {
                   if( m_editor )
                       m_editor->Close( false );
               } );
}


void EDITOR_TAB::DetachEditor()
{
#ifdef __WXMSW__
    if( m_embedded && m_editor && editorHandle() )
        restoreEditorWindow();
#endif

    m_embedded = false;
    m_shown = false;
    m_hiddenWindows.clear();

    if( m_editor )
    {
        m_editor->SetHiddenInHost( false );
        m_editor->Unbind( wxEVT_DESTROY, &EDITOR_TAB::onEditorDestroyed, this );
    }
}


void EDITOR_TAB::ClampWindowPos( void* aWindowPos )
{
#ifdef __WXMSW__
    WINDOWPOS* pos = static_cast<WINDOWPOS*>( aWindowPos );

    if( m_layouting || ( ( pos->flags & SWP_NOMOVE ) && ( pos->flags & SWP_NOSIZE ) ) )
        return;

    const wxRect rect = GetPageRect();

    pos->x    = rect.GetX();
    pos->y    = rect.GetY();
    pos->cx   = rect.GetWidth();
    pos->cy   = rect.GetHeight();
    pos->flags &= ~( SWP_NOMOVE | SWP_NOSIZE );
#else
    WXUNUSED( aWindowPos );
#endif
}


void EDITOR_TAB::FollowPage()
{
#ifdef __WXMSW__
    if( m_layouting || !m_embedded || !m_editor || !editorHandle() )
        return;

    HWND editor = static_cast<HWND>( editorHandle() );

    // A guest of its host takes the place of its page only, whoever asks otherwise: a
    // maximized or minimized window would take the whole screen, or none
    if( ::IsZoomed( editor ) || ::IsIconic( editor ) )
        ::ShowWindow( editor, SW_RESTORE );

    // Whatever moved or sized the editor window, it stays over its page
    m_layouting = true;
    LayoutEditor();
    m_layouting = false;
#endif
}


void EDITOR_TAB::ForwardActivation( bool aActive, void* aOtherWindow )
{
#ifdef __WXMSW__
    if( !m_embedded || !m_host )
        return;

    HWND host = static_cast<HWND>( m_host->GetHandle() );

    if( !host || !::IsWindow( host ) )
        return;

    if( aActive )
    {
        // The editor was activated: its host shows the active title bar, as if the editor
        // were a part of it
        ::SendMessage( host, WM_NCACTIVATE, TRUE, reinterpret_cast<LPARAM>( aOtherWindow ) );
    }
    else if( aOtherWindow != host )
    {
        // Something else than the host took the activation: the host is not active anymore
        ::SendMessage( host, WM_NCACTIVATE, FALSE, reinterpret_cast<LPARAM>( aOtherWindow ) );
    }
#else
    WXUNUSED( aActive );
    WXUNUSED( aOtherWindow );
#endif
}


bool EDITOR_TAB::IsEditorWindow( void* aHandle ) const
{
#ifdef __WXMSW__
    return aHandle != nullptr && editorHandle() == aHandle;
#else
    WXUNUSED( aHandle );
    return false;
#endif
}


void EDITOR_TAB::onSize( wxSizeEvent& aEvent )
{
    LayoutEditor();
    aEvent.Skip();
}


void EDITOR_TAB::onMove( wxMoveEvent& aEvent )
{
    LayoutEditor();
    aEvent.Skip();
}


void EDITOR_TAB::onEditorDestroyed( wxWindowDestroyEvent& aEvent )
{
    // The windows of the editor are destroyed first: their events are not for this tab
    if( aEvent.GetEventObject() != m_editor )
    {
        aEvent.Skip();
        return;
    }

    // The editor window is going away: nothing more is asked of the editor, its tab is
    // removed afterwards
#ifdef __WXMSW__
    if( m_embedded )
        forgetEditorWindow();
#endif

    m_embedded = false;
    m_shown = false;
    m_editor = nullptr;
    m_hiddenWindows.clear();

    CallAfter( [this]()
               {
                   if( m_onEditorGone )
                       m_onEditorGone( this );
               } );

    aEvent.Skip();
}


wxRect EDITOR_TAB::GetPageRect() const
{
    return wxRect( ClientToScreen( wxPoint( 0, 0 ) ), GetClientSize() );
}


#ifdef __WXMSW__
bool EDITOR_TAB::embedEditor()
{
    HWND editor = static_cast<HWND>( editorHandle() );
    HWND host = static_cast<HWND>( m_host->GetHandle() );

    if( !editor || !host )
        return false;

    // The page sets the place of the editor: a window yet to be maximized when shown, or a
    // maximized one, would take the whole screen
    m_editor->Maximize( false );

    if( ::IsZoomed( editor ) || ::IsIconic( editor ) )
        ::ShowWindow( editor, SW_RESTORE );

    m_style         = ::GetWindowLongPtr( editor, GWL_STYLE );
    m_extendedStyle = ::GetWindowLongPtr( editor, GWL_EXSTYLE );
    m_owner         = ::GetWindowLongPtr( editor, GWLP_HWNDPARENT );

    // No caption, no frame: the tab stands for the window title
    LONG_PTR style = m_style;

    style &= ~( WS_CAPTION | WS_THICKFRAME | WS_SYSMENU | WS_MINIMIZEBOX | WS_MAXIMIZEBOX );
    style |= WS_POPUP | WS_CLIPCHILDREN;
    ::SetWindowLongPtr( editor, GWL_STYLE, style );

    LONG_PTR extendedStyle = m_extendedStyle;

    extendedStyle &= ~( WS_EX_WINDOWEDGE | WS_EX_CLIENTEDGE | WS_EX_STATICEDGE
                        | WS_EX_DLGMODALFRAME | WS_EX_APPWINDOW );
    ::SetWindowLongPtr( editor, GWL_EXSTYLE, extendedStyle );

    // Owned by its host: the editor stays above it, is hidden when the host is minimized
    // and has no taskbar button of its own
    ::SetWindowLongPtr( editor, GWLP_HWNDPARENT, reinterpret_cast<LONG_PTR>( host ) );

    // Neither border, shadow nor rounding of all corners: the editor is part of its host;
    // its lower corners follow those of the host frame, see applyWindowRegion()
    ::DwmSetWindowAttribute( editor, DWM_ATTR_CORNER_PREFERENCE, &DWM_CORNER_DONOTROUND,
                             sizeof( DWM_CORNER_DONOTROUND ) );

    COLORREF noBorder = DWM_COLOR_NONE;
    ::DwmSetWindowAttribute( editor, DWM_ATTR_BORDER_COLOR, &noBorder, sizeof( noBorder ) );

    m_embedded = ::SetWindowSubclass( editor, editorSubclassProc, 1,
                                      reinterpret_cast<DWORD_PTR>( this ) ) != FALSE;

    if( m_embedded )
    {
        ::SetWindowPos( editor, nullptr, 0, 0, 0, 0,
                        SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE
                        | SWP_FRAMECHANGED );
        LayoutEditor();
        applyWindowRegion();
    }

    return m_embedded;
}


void EDITOR_TAB::applyWindowRegion()
{
    if( !m_embedded || !m_editor || !editorHandle() )
        return;

    HWND editor = static_cast<HWND>( editorHandle() );

    RECT rect;
    ::GetWindowRect( editor, &rect );

    const int width = rect.right - rect.left;
    const int height = rect.bottom - rect.top;

    if( width <= 0 || height <= 0 )
        return;

    // A window filling the screen has square corners, and so has the editor
    HWND host = m_host ? static_cast<HWND>( m_host->GetHandle() ) : nullptr;

    if( host && ::IsZoomed( host ) )
    {
        ::SetWindowRgn( editor, nullptr, TRUE );
        return;
    }

    // The lower right corner of the editor window follows the rounded corner of the frame of
    // its host; its lower left corner meets the tab bar and stays square
    const int radius = FromDIP( 8 );

    HRGN region = ::CreateRoundRectRgn( 0, -radius, width + 1, height + 1,
                                        2 * radius, 2 * radius );

    HRGN left = ::CreateRectRgn( 0, 0, radius, height + 1 );
    ::CombineRgn( region, region, left, RGN_OR );
    ::DeleteObject( left );

    ::SetWindowRgn( editor, region, TRUE );
}


void EDITOR_TAB::restoreEditorWindow()
{
    HWND editor = static_cast<HWND>( editorHandle() );

    forgetEditorWindow();

    if( !::IsWindow( editor ) )
        return;

    setEditorWindowsShown( true );

    // A window of its own again, were it to outlive its tab
    ::SetWindowRgn( editor, nullptr, TRUE );
    ::SetWindowLongPtr( editor, GWL_STYLE, m_style );
    ::SetWindowLongPtr( editor, GWL_EXSTYLE, m_extendedStyle );
    ::SetWindowLongPtr( editor, GWLP_HWNDPARENT, m_owner );
    ::SetWindowPos( editor, nullptr, 0, 0, 0, 0,
                    SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED );
}


void EDITOR_TAB::forgetEditorWindow()
{
    // From here on the editor window is not a guest any more, and must not come back to
    // this tab, which may be gone before the window is
    ::RemoveWindowSubclass( static_cast<HWND>( editorHandle() ), editorSubclassProc, 1 );
}


bool EDITOR_TAB::isOverPage() const
{
    HWND   editor = static_cast<HWND>( editorHandle() );
    RECT   actual;
    wxRect wanted = GetPageRect();

    if( !::GetWindowRect( editor, &actual ) )
        return true;

    return actual.left == wanted.GetLeft() && actual.top == wanted.GetTop()
           && actual.right - actual.left == wanted.GetWidth()
           && actual.bottom - actual.top == wanted.GetHeight();
}


void* EDITOR_TAB::editorHandle() const
{
    return m_editor ? m_editor->GetHandle() : nullptr;
}


void EDITOR_TAB::setEditorWindowsShown( bool aShown )
{
    if( aShown )
    {
        // Only the windows hidden here are shown again
        for( wxWindow* window : m_hiddenWindows )
        {
            HWND handle = static_cast<HWND>( window->GetHandle() );

            if( handle && ::IsWindow( handle ) )
                ::ShowWindow( handle, SW_SHOWNA );
        }

        m_hiddenWindows.clear();
        return;
    }

    for( wxWindow* child : m_editor->GetChildren() )
    {
        if( !wxDynamicCast( child, wxAuiFloatingFrame ) && !wxDynamicCast( child, wxDialog ) )
            continue;

        HWND handle = static_cast<HWND>( child->GetHandle() );

        if( handle && ::IsWindowVisible( handle ) )
        {
            ::ShowWindow( handle, SW_HIDE );
            m_hiddenWindows.push_back( child );
        }
    }
}
#endif
