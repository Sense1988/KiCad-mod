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

#ifndef EDITOR_TAB_H
#define EDITOR_TAB_H

#include <cstdint>
#include <functional>
#include <vector>

#include <wx/panel.h>

#include <frame_type.h>

class KIWAY_PLAYER;


/**
 * EDITOR_TAB
 *
 * A page of the editors notebook showing an editor inside the window hosting the notebook.
 *
 * The editor stays a window of its own: on Windows it is turned into a caption-less window
 * owned by its host and kept exactly over this page.  That way its menus, dialogs and popup
 * windows keep the behaviour they have in a window of their own.  Elsewhere the editor is
 * shown as a separate window and the page stays empty.
 */
class EDITOR_TAB : public wxPanel
{
public:
    /**
     * @param aHost is the window the editor is shown in.
     * @param aOnEditorGone is called, later, once the editor window has been destroyed.
     */
    EDITOR_TAB( wxWindow* aParent, KIWAY_PLAYER* aEditor, wxWindow* aHost,
                std::function<void( EDITOR_TAB* )> aOnEditorGone );

    ~EDITOR_TAB();

    KIWAY_PLAYER* GetEditor() const { return m_editor; }

    /**
     * Show the editor over the page.  The first call makes the editor a guest of the host.
     *
     * @return true if the editor is shown inside the host window.
     */
    bool ShowEditor();

    /**
     * Hide the editor: another tab is selected.  wxWidgets keeps thinking the editor is
     * shown, so that its document is not reloaded when its tab is selected again.
     */
    void HideEditor();

    /// Fit the editor window to the page
    void LayoutEditor();

    /// Give the keyboard focus to the editor
    void FocusEditor();

    /// Close the editor, as the tab close button does.  The tab goes away with the editor.
    void RequestClose();

    /**
     * Undo what being shown over the page did to the editor window.
     */
    void DetachEditor();

    /**
     * Called from the window procedure of the editor window, which is about to be moved or
     * sized: an editor shown over a page is neither moved nor sized on its own, it takes
     * the place of its page.
     */
    void ClampWindowPos( void* aWindowPos );

    /**
     * Called from the window procedure of the editor window, which was moved or sized:
     * it is put back over its page.
     */
    void FollowPage();

    /**
     * Called from the window procedure of the editor window when its activation changes:
     * the title bar of the host stays active while the editor is active.
     *
     * @param aActive is true when the editor is being activated.
     * @param aOtherWindow is the window being activated or deactivated with the editor.
     */
    void ForwardActivation( bool aActive, void* aOtherWindow );

    /// @return true if aHandle is the window of the editor shown by this tab
    bool IsEditorWindow( void* aHandle ) const;

    /// Rounds the lower corners of the editor window like the frame of its host
    void applyWindowRegion();

private:
    void onSize( wxSizeEvent& aEvent );
    void onMove( wxMoveEvent& aEvent );
    void onEditorDestroyed( wxWindowDestroyEvent& aEvent );

    /// @return the client area of the page, in screen coordinates
    wxRect GetPageRect() const;

#ifdef __WXMSW__
    /// Turn the editor window into a caption-less window owned by, and kept over, the page
    bool embedEditor();

    /// Make the editor window a window of its own again
    void restoreEditorWindow();

    /// Forget the window procedure of the editor window, which is going away
    void forgetEditorWindow();

    /// @return true if the editor window covers exactly the page
    bool isOverPage() const;

    void* editorHandle() const;

    /**
     * Windows of their own belonging to the editor, like undocked panels and modeless
     * dialogs, are shown or hidden with it: hidden, they would stay in front of the host.
     */
    void setEditorWindowsShown( bool aShown );
#else
    void forgetEditorWindow() {}
#endif

    KIWAY_PLAYER*                      m_editor;
    wxWindow*                          m_host;
    bool                               m_embedded;
    bool                               m_shown;
    bool                               m_layouting;   ///< The editor window is being positioned from here
    std::vector<wxWindow*>             m_hiddenWindows; ///< Editor windows hidden with the editor
    std::function<void( EDITOR_TAB* )> m_onEditorGone;

#ifdef __WXMSW__
    intptr_t m_style;          ///< Window style of the editor before it was embedded
    intptr_t m_extendedStyle;  ///< Extended window style of the editor before it was embedded
    intptr_t m_owner;          ///< Owner of the editor window before it was embedded
#endif
};

#endif // EDITOR_TAB_H
