/*
 * This program source code file is part of KiCad, a free EDA CAD application.
 *
 * Copyright (C) 2013 CERN (www.cern.ch)
 * Copyright The KiCad Developers, see AUTHORS.txt for contributors.
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, you may find one here:
 * http://www.gnu.org/licenses/old-licenses/gpl-2.0.html
 * or you may search the http://www.gnu.org website for the version 2 license,
 * or you may write to the Free Software Foundation, Inc.,
 * 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301, USA
 */

#ifndef KICAD_H
#define KICAD_H

#include <vector>

#include <vector>

#include <kiway_player.h>

class ACTION_TOOLBAR;
class BITMAP_BUTTON;
class EDA_BASE_FRAME;
class EDITORS_WINDOW;
class KICAD_SETTINGS;
class PANEL_KICAD_LAUNCHER;
class PLUGIN_CONTENT_MANAGER;
class PROJECT_TREE;
class PROJECT_TREE_PANE;
class LOCAL_HISTORY_PANE;
class UPDATE_MANAGER;

/**
 * The main KiCad project manager frame.  It is not a KIWAY_PLAYER.
 */
class KICAD_MANAGER_FRAME : public EDA_BASE_FRAME
{
public:
    KICAD_MANAGER_FRAME( wxWindow* parent, const wxString& title,
                         const wxPoint& pos, const wxSize& size );

    ~KICAD_MANAGER_FRAME();

    void OnIdle( wxIdleEvent& event );

    bool canCloseWindow( wxCloseEvent& aCloseEvent ) override;
    void doCloseWindow() override;
    void OnSize( wxSizeEvent& event ) override;

    void UnarchiveFiles();
    void RestoreLocalHistory();
    void RestoreCommitFromHistory( const wxString& aHash );
    void ToggleLocalHistory();
    bool HistoryPanelShown();

    void OnOpenFileInTextEditor( wxCommandEvent& event );
    void OnEditAdvancedCfg( wxCommandEvent& event );

    void OnFileHistory( wxCommandEvent& event );
    void OnClearFileHistory( wxCommandEvent& aEvent );
    void OnExit( wxCommandEvent& event );

    /** Create the status line (like a wxStatusBar). This is actually a KISTATUSBAR status bar.
     * the specified number of fields is the extra number of fields, not the full field count.
     * @return a KISTATUSBAR (derived from wxStatusBar)
     */
    wxStatusBar* OnCreateStatusBar( int number, long style, wxWindowID id,
                                    const wxString& name ) override;

    /**
     * Hides the tabs for Editor notebook if there is only 1 page
     */
    void HideTabsIfNeeded();

    wxString GetCurrentFileName() const override;

    /**
     * @brief Creates a project and imports a non-KiCad Schematic and PCB
     * @param aWindowTitle to display to the user when opening the files
     * @param aFilesWildcard that includes both PCB and Schematic files (from
     * wildcards_and_files_ext.h)
     * @param aSchFileExtensions e.g. { "sch" } or { "csa" }. Specify { "INPUT" } to copy input file.
     * @param aPcbFileExtensions e.g. { "brd" } or { "cpa" }. Specify { "INPUT" } to copy input file.
     * @param aSchFileType Type of Schematic File to import (from SCH_IO_MGR::SCH_FILE_T)
     * @param aPcbFileType Type of PCB File to import (from IO_MGR::PCB_FILE_T)
    */
    void ImportNonKiCadProject( const wxString& aWindowTitle, const wxString& aFilesWildcard,
                                const std::vector<std::string>& aSchFileExtensions,
                                const std::vector<std::string>& aPcbFileExtensions,
                                int aSchFileType, int aPcbFileType );

    /**
     * Import a non-KiCad project (or a standalone schematic/PCB file) from a path that has
     * already been selected by the user.  Prompts for the destination folder and converts
     * the input into a KiCad project.
     */
    void ImportNonKiCadProjectFromPath( const wxString& aInputPath,
                                        const std::vector<std::string>& aSchFileExtensions,
                                        const std::vector<std::string>& aPcbFileExtensions,
                                        int aSchFileType, int aPcbFileType );

    /**
     * Open dialog to import Altium project files.
     */
    void OnImportAltiumProjectFiles( wxCommandEvent& event );

    /**
     *  Open dialog to import CADSTAR Schematic and PCB Archive files.
     */
    void OnImportCadstarArchiveFiles( wxCommandEvent& event );

    /**
     *  Open dialog to import Eagle schematic and board files.
     */
    void OnImportEagleFiles( wxCommandEvent& event );

    /**
     *  Open dialog to import EasyEDA Std schematic and board files.
     */
    void OnImportEasyEdaFiles( wxCommandEvent& event );

    /**
     *  Open dialog to import EasyEDA Pro schematic and board files.
     */
    void OnImportEasyEdaProFiles( wxCommandEvent& event );

    /**
     *  Open dialog to import PADS Logic schematic and PCB files.
     */
    void OnImportPadsProjectFiles( wxCommandEvent& event );

    /**
     *  Open dialog to import gEDA/gaf schematic and PCB files.
     */
    void OnImportGedaFiles( wxCommandEvent& event );

    /**
     * Prints the current working directory name and the project name on the text panel.
     */
    void PrintPrjInfo();

    void RefreshProjectTree();

    /**
     * Creates a new project by setting up and initial project, schematic, and board files.
     *
     * The project file is copied from the kicad.pro template file if possible.  Otherwise,
     * a minimal project file is created from an empty project.  A minimal schematic and
     * board file are created to prevent the schematic and board editors from complaining.
     * If any of these files already exist, they are not overwritten.
     *
     * @param aProjectFileName is the absolute path of the project file name.
     * @param aCreateStubFiles specifies if an empty PCB and schematic should be created
     */
    void CreateNewProject( const wxFileName& aProjectFileName, bool aCreateStubFiles = true );

    /**
     * Unloads the active project, saving it if aSave is true, and closes its editors.
     *
     * The other projects listed in the project tree pane are left untouched.
     */
    bool CloseProject( bool aSave );

    /**
     * Closes the active project and removes it from the project tree pane.  If other
     * projects are still listed there, the most recently opened one of them is made active.
     */
    void CloseActiveProject();

    /**
     * Loads a project and makes it the active one, adding it to the project tree pane if it
     * is not listed yet.  The projects already listed there stay listed.
     *
     * @param aProjectFileName is the path to the project to load
     * @return true if the project was successfully loaded
     */
    bool LoadProject( const wxFileName& aProjectFileName );

    /**
     * Lists projects in the project tree pane without making them active.
     * Files which are not existing project files are ignored.
     */
    void AddProjectsToTree( const std::vector<wxString>& aProjectFileNames );

    /**
     * Removes a listed project from the project tree pane.  The active project cannot be
     * removed this way, use CloseActiveProject() instead.
     */
    void RemoveProjectFromTree( const wxString& aProjectFileName );

    /**
     * @return the projects listed in the project tree pane, in the order they were opened.
     */
    const std::vector<wxString>& GetTreeProjects() const { return m_treeProjects; }

    /**
     * @return true if both names designate the same project file.  A legacy project and its
     *         current format file are the same project.
     */
    static bool SameProjectFile( const wxString& aLeft, const wxString& aRight );

    /**
     * @return the project file of the project selected in the project tree pane, or of the
     *         active project if nothing is selected there.
     */
    wxString GetSelectedProjectFile();

    /**
     * @return the path of the project selected in the project tree pane, or of the active
     *         project if nothing is selected there.
     */
    wxString GetSelectedProjectPath();

    /**
     * Makes the project selected in the project tree pane the active project, if a different
     * project is selected there.
     *
     * @return false if switching was cancelled or failed.
     */
    bool ActivateSelectedProject();

    /**
     * Show an editor on a tab of the editors window of a project, and select its tab.
     *
     * @return true if the editor is shown inside that window.  False if the editor is a
     *         window of its own, which is then left alone.
     */
    bool ShowEditorInHost( KIWAY_PLAYER* aEditor );

    /// Show the library editors window, with the symbol and footprint editors on its tabs
    void ShowLibraryEditors();

    /// @return true if this instance shows the editors of a project, for the instance
    ///         which lists the projects and has no editors of its own
    bool IsEditorHostMode() const { return m_editorHostMode; }

    /// Makes this instance the host of the editors of a project
    void SetEditorHostMode( const wxString& aType )
    {
        m_editorHostMode = true;
        m_editorHostType = aType;
    }

    /// Show the editors this instance hosts, as asked on the command line
    void StartEditorHost();

    /**
     * Show an editor of a project in the editors window of that project, a window of its
     * own, which belongs to another instance of KiCad.
     *
     * @param aProjectFile is the project whose editor is wanted.
     * @param aType is "sch", "pcb", "ds" for the editors of the project, "lib", "lib-sym" or
     *             "lib-fp" for the library editors.
     * @return true if the editors window was asked to show the editor.
     */
    bool OpenEditorsWindow( const wxString& aProjectFile, const wxString& aType );

    void OpenJobsFile( const wxFileName& aFileName, bool aCreate = false,
                       bool aResaveProjectPreferences = true );


    void LoadSettings( APP_SETTINGS_BASE* aCfg ) override;

    void SaveSettings( APP_SETTINGS_BASE* aCfg ) override;

    void ShowChangedLanguage() override;
    void CommonSettingsChanged( int aFlags ) override;
    void ProjectChanged() override;

    void PreloadAllLibraries();

    /**
     * Called by sending a event with id = ID_INIT_WATCHED_PATHS
     * rebuild the list of watched paths
     */
    void OnChangeWatchedPaths( wxCommandEvent& aEvent );

    const wxString GetProjectFileName() const;

    bool IsProjectActive();
    // read only accessors
    const wxString SchFileName();
    const wxString SchLegacyFileName();
    const wxString PcbFileName();
    const wxString PcbLegacyFileName();

    void ReCreateTreePrj();

    /**
     * @param aIsExplicitUserSave is true to indicate the user ran a Save Project action explicitly
     *        Note that this parameter should currently *always* be false, because there is no
     *        explicit Save Project action in the project manager.  This means that anytime the
     *        project manager saves project local settings, it is an implicit save (and should not
     *        actually save the file if it was migrated)
     */
    void SaveOpenJobSetsToLocalSettings( bool aIsExplicitUserSave = false );

    wxWindow* GetToolCanvas() const override;

    std::shared_ptr<PLUGIN_CONTENT_MANAGER> GetPcm() { return m_pcm; };

    void SetPcmButton( BITMAP_BUTTON* aButton );

    void CreatePCM();   // creates the PLUGIN_CONTENT_MANAGER

    // Used only on Windows: stores the info message about file watcher
    wxString m_FileWatcherInfo;

    DECLARE_EVENT_TABLE()

protected:
    virtual void setupUIConditions() override;

    void doReCreateMenuBar() override;

    void onToolbarSizeChanged();

    void onNotebookPageCloseRequest( wxAuiNotebookEvent& evt );

    void onNotebookPageCountChanged( wxAuiNotebookEvent& evt );

private:
    void setupTools();
    void setupActions();

    void DoWithAcceptedFiles() override;

    APP_SETTINGS_BASE* config() const override;

    KICAD_SETTINGS* kicadSettings() const;

    const SEARCH_STACK& sys_search() override;

    wxString help_name() override;

    void updatePcmButtonBadge();

    /**
     * Lists a project in the project tree pane, in the order projects were opened.
     */
    void addTreeProject( const wxString& aProjectFileName );

    /**
     * Removes listed projects whose file no longer exists.  The active project is kept.
     */
    void pruneTreeProjects();

    /**
     * @return the listed projects with the active one first, to restore them at the next start.
     */
    std::vector<wxString> GetRestorableTreeProjects() const;

    /// Runs the action showing an editor of the given type in this instance
    void RunEditorAction( FRAME_T aType );

    /// Removes the editor hosts which are gone from the list of editor hosts
    void cleanEditorHostProcesses();

    long FindEditorHostProcess( const wxString& aProjectFile );

    /// Asks the editors window of another instance to show an editor, or only to come forward
    void RaiseEditorsWindow( long aPid, FRAME_T aType );

    /// Closes the editors window of another instance
    void CloseEditorsWindow( long aPid );

private:
    bool                  m_openSavedWindows;
    bool                  m_restoredFromHistory;  ///< Set after restore to mark editors dirty
    int                   m_leftWinWidth;
    bool                  m_active_project;
    bool                  m_showHistoryPanel;

    PROJECT_TREE_PANE*    m_projectTreePane;
    LOCAL_HISTORY_PANE*   m_historyPane;
    wxAuiNotebook*        m_notebook;
    PANEL_KICAD_LAUNCHER* m_launcher;
    int                    m_lastToolbarIconSize;

    /// Window showing the schematic, PCB and drawing sheet editors on its tabs
    EDITORS_WINDOW*        m_editorsFrame;
    /// Window showing the symbol and footprint editors on its tabs
    EDITORS_WINDOW*        m_libraryFrame;

    /// Projects listed in the project tree pane, in the order they were opened
    std::vector<wxString>  m_treeProjects;

    /// Shows the editors of a project in an editors window of their own, for another instance
    bool     m_editorHostMode;
    wxString m_editorHostType;

    /// The instances showing the editors of the projects
    struct EDITOR_HOST_PROCESS
    {
        wxString project;
        long     pid;
    };

    std::vector<EDITOR_HOST_PROCESS> m_editorHosts;
    long                     m_libraryHostPid;

    std::shared_ptr<PLUGIN_CONTENT_MANAGER> m_pcm;
    BITMAP_BUTTON*                          m_pcmButton;
    int                                     m_pcmUpdateCount;
    std::unique_ptr<UPDATE_MANAGER>         m_updateManager;
};


// The C++ project manager includes a single PROJECT in its link image.
class PROJECT;
extern PROJECT& Prj();

#endif
