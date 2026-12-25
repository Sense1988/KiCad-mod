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

#include <editor_tab_bar.h>

#include <algorithm>

#include <wx/aui/auibook.h>
#include <wx/control.h>
#include <wx/dcbuffer.h>
#include <wx/dcscreen.h>
#include <wx/settings.h>

#ifdef __WXMSW__
#include <wx/fontutil.h>
#include <wx/msw/wrapwin.h>
#endif

namespace
{
// The width of the strip: one vertical tab per page, stacked from the top
constexpr int TAB_WIDTH_DIP = 30;
constexpr int TOP_PADDING_DIP = 6;
constexpr int BOTTOM_PADDING_DIP = 4;
constexpr int CLOSE_SIZE_DIP = 12;
constexpr int CLOSE_GAP_DIP = 3;
constexpr int TAB_MARGIN_DIP = 3;
constexpr int TAB_SIDE_MARGIN_DIP = 2;
constexpr int CORNER_RADIUS_DIP = 5;
constexpr int CHAR_GAP_DIP = 1;
} // namespace

namespace
{
/// @return the title without its spaces: written vertically, a space would be a blank line
wxString compactTitle( const wxString& aTitle )
{
    wxString title = aTitle;

    title.Replace( wxS( " " ), wxS( "" ) );
    title.Replace( wxString( wxUniChar( 0x3000 ) ), wxS( "" ) );

    return title;
}


/**
 * @return the distance between the characters of a title written vertically: the height of
 * its tallest glyph plus a small gap, so that the glyphs never touch
 */
int verticalCharStep( wxDC& aDc, const wxString& aTitle, int aGap )
{
    int step = 0;

    for( size_t ii = 0; ii < aTitle.length(); ++ii )
    {
        wxCoord w = 0, h = 0;

        aDc.GetTextExtent( aTitle.Mid( ii, 1 ), &w, &h );
        step = std::max( step, static_cast<int>( h ) );
    }

    return std::max( 1, step + aGap );
}
} // namespace


EDITOR_TAB_BAR::EDITOR_TAB_BAR( wxWindow* aParent, wxAuiNotebook* aNotebook ) :
        wxPanel( aParent, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxNO_BORDER | wxWANTS_CHARS ),
        m_notebook( aNotebook ),
        m_width( 0 ),
        m_hoverTab( -1 ),
        m_hoverClose( false ),
        m_shown( true )
{
    SetBackgroundStyle( wxBG_STYLE_PAINT );
    SetBackgroundColour( wxSystemSettings::GetColour( wxSYS_COLOUR_BTNFACE ) );

#ifdef __WXMSW__
    // The titles are written in the font of the title bars of the windows
    NONCLIENTMETRICS ncm = {};
    ncm.cbSize = sizeof( NONCLIENTMETRICS );

    if( SystemParametersInfoW( SPI_GETNONCLIENTMETRICS, sizeof( ncm ), &ncm, 0 ) )
        SetFont( wxFont( wxNativeFontInfo( ncm.lfCaptionFont, this ) ) );
    else
        SetFont( wxSystemSettings::GetFont( wxSYS_DEFAULT_GUI_FONT ) );
#else
    SetFont( wxSystemSettings::GetFont( wxSYS_DEFAULT_GUI_FONT ) );
#endif

    m_width = FromDIP( TAB_WIDTH_DIP );
    SetMinSize( wxSize( m_width, -1 ) );

    Bind( wxEVT_PAINT, &EDITOR_TAB_BAR::onPaint, this );
    Bind( wxEVT_SIZE, &EDITOR_TAB_BAR::onSize, this );
    Bind( wxEVT_LEFT_DOWN, &EDITOR_TAB_BAR::onLeftDown, this );
    Bind( wxEVT_LEFT_DCLICK, &EDITOR_TAB_BAR::onLeftDown, this );
    Bind( wxEVT_MOTION, &EDITOR_TAB_BAR::onMotion, this );
    Bind( wxEVT_LEAVE_WINDOW, &EDITOR_TAB_BAR::onLeave, this );

    m_notebook->Bind( wxEVT_AUINOTEBOOK_PAGE_CHANGED, &EDITOR_TAB_BAR::onNotebookPages, this );
    m_notebook->Bind( wxEVT_AUINOTEBOOK_PAGE_CLOSED, &EDITOR_TAB_BAR::onNotebookPages, this );

    Sync();
}


void EDITOR_TAB_BAR::Sync()
{
    std::vector<wxString> titles;

    for( size_t ii = 0; ii < m_notebook->GetPageCount(); ++ii )
        titles.push_back( m_notebook->GetPageText( ii ) );

    m_titles = titles;

    bool shown = !m_titles.empty();

    if( shown != m_shown )
    {
        m_shown = shown;
        Show( shown );

        if( wxWindow* parent = GetParent() )
            parent->Layout();
    }

    if( m_hoverTab >= static_cast<int>( m_titles.size() ) )
    {
        m_hoverTab = -1;
        m_hoverClose = false;
    }

    layoutTabs();
    Refresh();
}


void EDITOR_TAB_BAR::recomputeWidth()
{
    m_width = FromDIP( TAB_WIDTH_DIP );
    SetMinSize( wxSize( m_width, -1 ) );
}


void EDITOR_TAB_BAR::layoutTabs()
{
    wxScreenDC dc;

    wxFont boldFont = GetFont();
    boldFont.MakeBold();
    dc.SetFont( boldFont );

    const int clientWidth = GetClientSize().x > 0 ? GetClientSize().x : m_width;
    const int topPadding = FromDIP( TOP_PADDING_DIP );
    const int bottomPadding = FromDIP( BOTTOM_PADDING_DIP );
    const int closeSize = FromDIP( CLOSE_SIZE_DIP );
    const int closeGap = FromDIP( CLOSE_GAP_DIP );
    const int margin = FromDIP( TAB_MARGIN_DIP );
    const int sideMargin = FromDIP( TAB_SIDE_MARGIN_DIP );
    const int width = std::max( 1, clientWidth - 2 * sideMargin );

    int y = margin;

    m_items.resize( m_titles.size() );

    for( size_t ii = 0; ii < m_titles.size(); ++ii )
    {
        // The title is written vertically, one character per line: the tab is as tall as the
        // title needs, never more
        const wxString compact = compactTitle( m_titles[ii] );
        const int      charStep = verticalCharStep( dc, compact, FromDIP( CHAR_GAP_DIP ) );
        const int      tabHeight = topPadding + static_cast<int>( compact.length() ) * charStep
                                   + closeGap + closeSize + bottomPadding;

        TAB_ITEM& item = m_items[ii];

        item.rect = wxRect( sideMargin, y, width, tabHeight );
        item.closeRect = wxRect( item.rect.x + ( width - closeSize ) / 2,
                                 y + tabHeight - bottomPadding - closeSize,
                                 closeSize, closeSize );

        y += tabHeight + margin;
    }
}


int EDITOR_TAB_BAR::hitTest( const wxPoint& aPos ) const
{
    for( size_t ii = 0; ii < m_items.size(); ++ii )
    {
        if( m_items[ii].rect.Contains( aPos ) )
            return static_cast<int>( ii );
    }

    return -1;
}


void EDITOR_TAB_BAR::onPaint( wxPaintEvent& aEvent )
{
    wxAutoBufferedPaintDC dc( this );

    const bool dark = wxSystemSettings::GetAppearance().IsDark();

    const wxColour background = wxSystemSettings::GetColour( wxSYS_COLOUR_BTNFACE );
    const wxColour windowColour = wxSystemSettings::GetColour( wxSYS_COLOUR_WINDOW );
    const wxColour textColour = wxSystemSettings::GetColour( wxSYS_COLOUR_BTNTEXT );
    const wxColour accent = wxSystemSettings::GetColour( wxSYS_COLOUR_HIGHLIGHT );

    // The selected tab is tinted like a checked toolbar button: the accent colour washed out
    // with the window background
    const wxColour activeBackground( ( accent.Red() * 3 + windowColour.Red() * 7 ) / 10,
                                     ( accent.Green() * 3 + windowColour.Green() * 7 ) / 10,
                                     ( accent.Blue() * 3 + windowColour.Blue() * 7 ) / 10 );
    const wxColour separator = background.ChangeLightness( dark ? 150 : 85 );
    const wxColour hoverBackground = background.ChangeLightness( dark ? 120 : 110 );

    dc.SetBackground( wxBrush( background ) );
    dc.Clear();

    wxFont normalFont = GetFont();
    wxFont boldFont = normalFont;
    boldFont.MakeBold();

    const int selection = m_notebook->GetSelection();
    const wxSize clientSize = GetClientSize();

    layoutTabs();

    const int topPadding = FromDIP( TOP_PADDING_DIP );
    const int closeGap = FromDIP( CLOSE_GAP_DIP );
    const int charGap = FromDIP( CHAR_GAP_DIP );
    const int cornerRadius = FromDIP( CORNER_RADIUS_DIP );
    const int margin = FromDIP( TAB_MARGIN_DIP );
    const wxColour tabSeparator = separator.ChangeLightness( dark ? 170 : 70 );

    for( size_t ii = 0; ii < m_items.size(); ++ii )
    {
        const TAB_ITEM& item = m_items[ii];
        const bool      active = static_cast<int>( ii ) == selection;
        const bool      hover = static_cast<int>( ii ) == m_hoverTab;

        if( active )
            dc.SetBrush( wxBrush( activeBackground ) );
        else if( hover )
            dc.SetBrush( wxBrush( hoverBackground ) );
        else
            dc.SetBrush( wxBrush( background ) );

        dc.SetPen( wxPen( active ? accent : separator ) );
        dc.DrawRoundedRectangle( item.rect.x, item.rect.y, item.rect.width - 1,
                                 item.rect.height - 1, cornerRadius );

        // Title written vertically: one character per line, centered, elided to the room
        // left by the close button
        const wxFont& font = active ? boldFont : normalFont;
        dc.SetFont( font );

        wxString  label = compactTitle( m_titles[ii] );
        const int charStep = verticalCharStep( dc, label, charGap );
        const int textTop = item.rect.y + topPadding;
        const int textRoom = std::max( 0, item.closeRect.y - closeGap - textTop );
        const int maxChars = charStep > 0 ? textRoom / charStep : 0;

        if( static_cast<int>( label.length() ) > maxChars )
        {
            if( maxChars > 1 )
                label = label.Left( maxChars - 1 ) + wxString( wxUniChar( 0x2026 ) );
            else
                label.clear();
        }

        dc.SetTextForeground( textColour );

        for( size_t jj = 0; jj < label.length(); ++jj )
        {
            const wxString ch = label.Mid( jj, 1 );
            wxCoord        chW = 0, chH = 0;
            dc.GetTextExtent( ch, &chW, &chH );

            dc.DrawText( ch, item.rect.x + ( item.rect.width - chW ) / 2,
                         textTop + static_cast<int>( jj ) * charStep + ( charStep - chH ) / 2 );
        }

        // Close button: a bold cross on a small rounded pad, so that it reads at a glance
        const bool closeHover = hover && m_hoverClose;
        wxRect     closeRect = item.closeRect;
        closeRect.Deflate( FromDIP( 1 ) );

        if( closeHover )
        {
            dc.SetPen( *wxTRANSPARENT_PEN );
            dc.SetBrush( wxBrush( wxColour( 232, 17, 35 ) ) );
            dc.DrawRoundedRectangle( closeRect, FromDIP( 3 ) );
        }
        else
        {
            dc.SetPen( wxPen( textColour.ChangeLightness( dark ? 160 : 80 ) ) );
            dc.SetBrush( *wxTRANSPARENT_BRUSH );
            dc.DrawRoundedRectangle( closeRect, FromDIP( 3 ) );
        }

        dc.SetPen( wxPen( closeHover ? *wxWHITE : textColour, FromDIP( 2 ) ) );

        const int inset = FromDIP( 3 );
        const int x1 = closeRect.x + inset;
        const int y1 = closeRect.y + inset;
        const int x2 = closeRect.GetRight() - inset;
        const int y2 = closeRect.GetBottom() - inset;

        dc.DrawLine( x1, y1, x2, y2 );
        dc.DrawLine( x1, y2, x2, y1 );
    }

    // A short line between the tabs tells them apart
    dc.SetPen( wxPen( tabSeparator, FromDIP( 2 ) ) );

    for( size_t ii = 0; ii + 1 < m_items.size(); ++ii )
    {
        const wxRect& rect = m_items[ii].rect;
        const int     lineY = rect.GetBottom() + margin / 2;
        const int     inset = rect.width / 4;

        dc.DrawLine( rect.x + inset, lineY, rect.GetRight() - inset, lineY );
    }

    // Edge against the page area
    dc.SetPen( wxPen( separator ) );
    dc.DrawLine( clientSize.x - 1, 0, clientSize.x - 1, clientSize.y );
}


void EDITOR_TAB_BAR::onSize( wxSizeEvent& aEvent )
{
    layoutTabs();
    Refresh();
    aEvent.Skip();
}


void EDITOR_TAB_BAR::onLeftDown( wxMouseEvent& aEvent )
{
    int index = hitTest( aEvent.GetPosition() );

    if( index < 0 )
        return;

    if( m_items[index].closeRect.Contains( aEvent.GetPosition() ) )
        requestClose( index );
    else
        m_notebook->SetSelection( index );
}


void EDITOR_TAB_BAR::onMotion( wxMouseEvent& aEvent )
{
    const wxPoint pos = aEvent.GetPosition();
    int           index = hitTest( pos );
    bool          overClose = index >= 0 && m_items[index].closeRect.Contains( pos );

    if( index != m_hoverTab || overClose != m_hoverClose )
    {
        m_hoverTab = index;
        m_hoverClose = overClose;
        Refresh();

        if( index >= 0 )
            SetToolTip( m_titles[index] );
        else
            UnsetToolTip();

        SetCursor( overClose ? wxCursor( wxCURSOR_HAND ) : wxNullCursor );
    }

    aEvent.Skip();
}


void EDITOR_TAB_BAR::onLeave( wxMouseEvent& aEvent )
{
    if( m_hoverTab >= 0 || m_hoverClose )
    {
        m_hoverTab = -1;
        m_hoverClose = false;
        SetCursor( wxNullCursor );
        Refresh();
    }

    aEvent.Skip();
}


void EDITOR_TAB_BAR::onNotebookPages( wxAuiNotebookEvent& aEvent )
{
    Sync();
    aEvent.Skip();
}


void EDITOR_TAB_BAR::requestClose( int aIndex )
{
    // What the close button of a notebook tab sends: the editor of the page may refuse to
    // close, and the page goes away with its editor
    wxAuiNotebookEvent event( wxEVT_AUINOTEBOOK_PAGE_CLOSE, m_notebook->GetId() );

    event.SetSelection( aIndex );
    event.SetEventObject( m_notebook );
    m_notebook->ProcessWindowEvent( event );

    if( event.IsAllowed() )
        m_notebook->DeletePage( aIndex );
}
