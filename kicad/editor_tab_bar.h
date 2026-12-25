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

#ifndef EDITOR_TAB_BAR_H
#define EDITOR_TAB_BAR_H

#include <vector>

#include <wx/gdicmn.h>
#include <wx/panel.h>
#include <wx/string.h>

class wxAuiNotebook;
class wxAuiNotebookEvent;


/**
 * EDITOR_TAB_BAR
 *
 * A vertical strip of tabs shown on the left side of an editors window.  It lists the pages of
 * the notebook of the window, one tab per page, and selects them in the notebook.  The tabs are
 * stacked from the top, each as tall as its title, which is written vertically, one character per line.
 *
 * The tabs of the notebook itself stay hidden: wxAuiNotebook has no vertical tabs (the
 * wxAUI_NB_LEFT style is not implemented), hence this bar beside it.
 */
class EDITOR_TAB_BAR : public wxPanel
{
public:
    /**
     * @param aParent is the window the bar is shown in.
     * @param aNotebook is the notebook whose pages the tabs stand for.
     */
    EDITOR_TAB_BAR( wxWindow* aParent, wxAuiNotebook* aNotebook );

    /**
     * Match the tabs to the pages of the notebook: titles and count.
     *
     * The bar is shown as soon as the notebook has a page.
     */
    void Sync();

private:
    struct TAB_ITEM
    {
        wxRect rect;       ///< The whole tab
        wxRect closeRect;  ///< The close button of the tab
    };

    /// @return the width the tabs need for their titles
    void recomputeWidth();

    /// Fit the tab rectangles to the current size of the bar
    void layoutTabs();

    /// @return the tab at aPos, or -1
    int hitTest( const wxPoint& aPos ) const;

    void onPaint( wxPaintEvent& aEvent );
    void onSize( wxSizeEvent& aEvent );
    void onLeftDown( wxMouseEvent& aEvent );
    void onMotion( wxMouseEvent& aEvent );
    void onLeave( wxMouseEvent& aEvent );
    void onNotebookPages( wxAuiNotebookEvent& aEvent );

    /// Ask the editor of a page to close, as the close button of a notebook tab does
    void requestClose( int aIndex );

    wxAuiNotebook*        m_notebook;
    std::vector<wxString> m_titles;
    std::vector<TAB_ITEM> m_items;
    int                   m_width;       ///< Width of the bar in pixels
    int                   m_hoverTab;    ///< Tab under the mouse, or -1
    bool                  m_hoverClose;  ///< The close button of the hovered tab is under the mouse
    bool                  m_shown;       ///< The bar is currently shown
};

#endif // EDITOR_TAB_BAR_H
