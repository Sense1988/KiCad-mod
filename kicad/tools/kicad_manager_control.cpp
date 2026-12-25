/*
 * This program source code file is part of KiCad, a free EDA CAD application.
 *
 * Copyright (C) 2019 CERN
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

#include <wildcards_and_files_ext.h>
#include <common.h>
#include <env_vars.h>
#include <executable_names.h>
#include <pgm_base.h>
#include <pgm_kicad.h>
#include <policy_keys.h>
#include <kiway.h>
#include <kicad_manager_frame.h>
#include <kiplatform/policy.h>
#include <kiplatform/secrets.h>
#include <kiplatform/ui.h>
#include <confirm.h>
#include <kidialog.h>
#include <project/project_file.h>
#include <project/project_local_settings.h>
#include <settings/common_settings.h>
#include <settings/settings_manager.h>
#include <settings/kicad_settings.h>
#include <tool/selection.h>
#include <tool/tool_event.h>
#include <tool/tool_manager.h>
#include <tool/common_control.h>
#include <tools/kicad_manager_actions.h>
#include <tools/kicad_manager_control.h>
#include <dialogs/panel_design_block_lib_table.h>
#include <dialogs/dialog_template_selector.h>
#include <dialogs/git/dialog_git_repository.h>
#include <git/git_clone_handler.h>
#include <gestfich.h>
#include <paths.h>
#include <env_vars.h>
#include <wx/dir.h>
#include <wx/filedlg.h>
#include "dialog_pcm.h"
#include <project/project_archiver.h>
#include <project_tree_pane.h>
#include <project_tree.h>
#include <project_tree_traverser.h>
#include <launch_ext.h>

#include "widgets/filedlg_new_project.h"
#include <sch_io/sch_io_mgr.h>
#include <pcb_io/pcb_io_mgr.h>
#include <cli/exit_codes.h>
#include <jobs/job_sym_upgrade.h>
#include <jobs/job_fp_upgrade.h>
#include <libraries/library_manager.h>
#include <libraries/library_table.h>
#include <reporter.h>
#include <widgets/wx_progress_reporters.h>
#include <wx/file.h>
#include <wx/filefn.h>
#include <wx/filename.h>
#include <wx/msgdlg.h>
#include <wx/regex.h>
#include <algorithm>
#include <set>

namespace
{
int countConvertedSymbols( const wxString& aPath )
{
    // Count top-level symbols only.  In a .kicad_sym file each top-level symbol
    // starts with exactly one tab followed by "(symbol \"", while its sub-units
    // (NAME_1_1, etc.) are indented with two tabs.  A plain line scan avoids the
    // wxRegEx match-offset loop, which can fail to advance on certain symbol
    // names and hang the UI thread.
    wxFile file;

    if( !file.Open( aPath, wxFile::read ) )
        return 0;

    const wxFileOffset len = file.Length();

    if( len <= 0 )
        return 0;

    std::string data( static_cast<size_t>( len ), '\0' );
    file.Read( data.data(), static_cast<size_t>( len ) );

    const wxString     text = wxString::FromUTF8( data );
    const wxString     topLevel = wxS( "\t(symbol \"" );
    int                count = 0;
    size_t             lineStart = 0;

    while( lineStart < text.Len() )
    {
        const size_t lineEnd = text.Find( wxS( '\n' ), lineStart );
        const size_t stop = ( lineEnd == wxString::npos ) ? text.Len() : lineEnd;

        if( text.Mid( lineStart, stop - lineStart ).StartsWith( topLevel ) )
            count++;

        if( lineEnd == wxString::npos )
            break;

        lineStart = lineEnd + 1;
    }

    return count;
}


int countConvertedFootprints( const wxString& aDir )
{
    if( !wxDirExists( aDir ) )
        return 0;

    wxArrayString files;
    wxDir::GetAllFiles( aDir, &files, wxS( "*.kicad_mod" ) );
    return static_cast<int>( files.GetCount() );
}
}


KICAD_MANAGER_CONTROL::KICAD_MANAGER_CONTROL() :
        TOOL_INTERACTIVE( "kicad.Control" ),
        m_frame( nullptr ),
        m_inShowPlayer( false )
{
}


void KICAD_MANAGER_CONTROL::Reset( RESET_REASON aReason )
{
    m_frame = getEditFrame<KICAD_MANAGER_FRAME>();
}


wxFileName KICAD_MANAGER_CONTROL::newProjectDirectory( wxString* aFileName, bool isRepo )
{
    wxString default_filename = aFileName ? *aFileName : wxString();

    wxString        default_dir = m_frame->GetMruPath();
    wxFileDialog    dlg( m_frame, _( "Create New Project" ), default_dir, default_filename,
                         ( isRepo ? wxString( "" ) : FILEEXT::ProjectFileWildcard() ),
                         wxFD_SAVE | wxFD_OVERWRITE_PROMPT );

    dlg.AddShortcut( PATHS::GetDefaultUserProjectsPath() );

    // Add a "Create a new directory" checkbox
    FILEDLG_NEW_PROJECT newProjectHook;
    dlg.SetCustomizeHook( newProjectHook );

    KIPLATFORM::UI::AllowNetworkFileSystems( &dlg );

    if( dlg.ShowModal() == wxID_CANCEL )
        return wxFileName();

    wxFileName pro( dlg.GetPath() );

    // wxFileName automatically extracts an extension.  But if it isn't
    // a .pro extension, we should keep it as part of the filename
    if( !pro.GetExt().IsEmpty() && pro.GetExt().ToStdString() != FILEEXT::ProjectFileExtension )
        pro.SetName( pro.GetName() + wxT( "." ) + pro.GetExt() );

    pro.SetExt( FILEEXT::ProjectFileExtension ); // enforce extension

    if( !pro.IsAbsolute() )
        pro.MakeAbsolute();

    // Append a new directory with the same name of the project file.
    bool createNewDir = false;

    createNewDir = newProjectHook.GetCreateNewDir();

    if( createNewDir )
        pro.AppendDir( pro.GetName() );

    // Check if the project directory is empty if it already exists.
    wxDir directory( pro.GetPath() );

    if( !pro.DirExists() )
    {
        if( !pro.Mkdir() )
        {
            wxString msg;
            msg.Printf( _( "Folder '%s' could not be created.\n\n"
                           "Make sure you have write permissions and try again." ),
                        pro.GetPath() );
            DisplayErrorMessage( m_frame, msg );
            return wxFileName();
        }
    }
    else if( directory.HasFiles() )
    {
        wxString msg = _( "The selected folder is not empty.  It is recommended that you "
                          "create projects in their own empty folder.\n\n"
                          "Do you want to continue?" );

        if( !IsOK( m_frame, msg ) )
            return wxFileName();
    }

    return pro;
}


int KICAD_MANAGER_CONTROL::NewProject( const TOOL_EVENT& aEvent )
{
    // The built-in "default" template lives in the stable default user templates path so that it
    // is always available regardless of how KICAD_USER_TEMPLATE_DIR is configured.  Seeding it
    // into KICAD_USER_TEMPLATE_DIR would hide the default whenever the user points that variable
    // at a custom location of their own.  See https://gitlab.com/kicad/code/kicad/-/issues/24343
    wxFileName defaultTemplate = EnsureDefaultProjectTemplate( PATHS::GetUserTemplatesPath() );

    KICAD_SETTINGS* settings = GetAppSettings<KICAD_SETTINGS>( "kicad" );

    wxString userTemplatesPath;
    wxString systemTemplatesPath;

    auto resolveTemplateDir = []( const wxString& aValue ) -> wxString
    {
        wxString resolved = ExpandEnvVarSubstitutions( aValue, nullptr );

        // Skip values with unresolved references so we don't seed the selector with a
        // bogus path that doesn't exist on disk.
        if( resolved.Contains( wxT( "${" ) ) || resolved.Contains( wxT( "$(" ) ) )
            return wxEmptyString;

        wxFileName templatePath;
        templatePath.AssignDir( resolved );
        templatePath.Normalize( FN_NORMALIZE_FLAGS | wxPATH_NORM_ENV_VARS );
        return templatePath.GetFullPath();
    };

    ENV_VAR_MAP_CITER itUser = Pgm().GetLocalEnvVariables().find( "KICAD_USER_TEMPLATE_DIR" );

    if( itUser != Pgm().GetLocalEnvVariables().end() && itUser->second.GetValue() != wxEmptyString )
        userTemplatesPath = resolveTemplateDir( itUser->second.GetValue() );

    std::optional<wxString> v = ENV_VAR::GetVersionedEnvVarValue( Pgm().GetLocalEnvVariables(),
                                                                  wxT( "TEMPLATE_DIR" ) );

    if( v && !v->IsEmpty() )
        systemTemplatesPath = resolveTemplateDir( *v );

    // Point the selector at the seeded "default" template directory itself (not the whole user
    // templates root) so that only the built-in default is offered as a built-in.  Scanning the
    // root would mislabel the user's own templates there as built-ins and disable editing them.
    wxString defaultTemplatesPath;

    if( defaultTemplate.IsOk() )
        defaultTemplatesPath = resolveTemplateDir( defaultTemplate.GetPath() );

    // The selector scans a directory containing a "meta" subdir as a single template, otherwise
    // it iterates the immediate subdirectories.  The default template's parent directory is the
    // template root, so if KICAD_USER_TEMPLATE_DIR or the system template dir already point at
    // that root the default is scanned there; skip the dedicated default scan to avoid duplicates.
    if( !defaultTemplatesPath.IsEmpty() )
    {
        wxFileName defaultRootFn = defaultTemplate;
        defaultRootFn.RemoveLastDir();
        wxString defaultRoot = resolveTemplateDir( defaultRootFn.GetPath() );

        if( defaultRoot == userTemplatesPath || defaultRoot == systemTemplatesPath )
            defaultTemplatesPath = wxEmptyString;
    }

    // If we have no template source at all and could not seed the default, fall back to creating
    // an empty project directory directly.
    if( !defaultTemplate.IsOk() && userTemplatesPath.IsEmpty() && systemTemplatesPath.IsEmpty() )
    {
        wxFileName pro = newProjectDirectory();

        if( !pro.IsOk() )
            return -1;

        m_frame->CreateNewProject( pro );
        m_frame->LoadProject( pro );

        return 0;
    }

    // Use RunMainStack to show the dialog on the main stack instead of the coroutine stack.
    // This is necessary because the template selector uses a WebView which triggers WebKit's
    // JavaScript VM initialization. WebKit's stack validation fails on coroutine stacks.
    int      result = wxID_CANCEL;
    wxString selectedTemplatePath;
    wxPoint  templateWindowPos;
    wxSize   templateWindowSize;
    wxString projectToEdit;
    wxString browsedTemplatesPath;

    RunMainStack(
            [&]()
            {
                DIALOG_TEMPLATE_SELECTOR ps( m_frame, settings->m_TemplateWindowPos,
                                             settings->m_TemplateWindowSize, userTemplatesPath,
                                             systemTemplatesPath, defaultTemplatesPath,
                                             settings->m_RecentTemplates,
                                             settings->m_BrowsedTemplatesPath );

                result = ps.ShowModal();
                templateWindowPos = ps.GetPosition();
                templateWindowSize = ps.GetSize();
                projectToEdit = ps.GetProjectToEdit();
                browsedTemplatesPath = ps.GetBrowsedTemplatesPath();

                PROJECT_TEMPLATE* templ = ps.GetSelectedTemplate();

                if( templ )
                {
                    wxFileName htmlFile = templ->GetHtmlFile();
                    htmlFile.RemoveLastDir();
                    selectedTemplatePath = htmlFile.GetPath();
                }
            } );

    settings->m_TemplateWindowPos = templateWindowPos;
    settings->m_TemplateWindowSize = templateWindowSize;
    settings->m_BrowsedTemplatesPath = browsedTemplatesPath;

    // Check if user wants to edit a template instead of creating new project
    if( result == wxID_APPLY )
    {
        if( !projectToEdit.IsEmpty() && wxFileExists( projectToEdit ) )
        {
            m_frame->LoadProject( wxFileName( projectToEdit ) );
            return 0;
        }
    }

    if( result != wxID_OK )
        return -1;

    if( selectedTemplatePath.IsEmpty() )
    {
        wxMessageBox( _( "No project template was selected.  Cannot generate new project." ), _( "Error" ),
                      wxOK | wxICON_ERROR, m_frame );

        return -1;
    }

    // Recreate the template object from the saved path
    PROJECT_TEMPLATE selectedTemplate( selectedTemplatePath );

    wxString        default_dir = wxFileName( Prj().GetProjectFullName() ).GetPathWithSep();
    wxString        title = _( "New Project Folder" );
    wxFileDialog    dlg( m_frame, title, default_dir, wxEmptyString, FILEEXT::ProjectFileWildcard(),
                         wxFD_SAVE | wxFD_OVERWRITE_PROMPT );

    dlg.AddShortcut( PATHS::GetDefaultUserProjectsPath() );

    FILEDLG_NEW_PROJECT newProjectHook;
    dlg.SetCustomizeHook( newProjectHook );

    KIPLATFORM::UI::AllowNetworkFileSystems( &dlg );

    if( dlg.ShowModal() == wxID_CANCEL )
        return -1;

    wxFileName fn( dlg.GetPath() );

    if( !fn.GetExt().IsEmpty() && fn.GetExt().ToStdString() != FILEEXT::ProjectFileExtension )
        fn.SetName( fn.GetName() + wxT( "." ) + fn.GetExt() );

    fn.SetExt( FILEEXT::ProjectFileExtension );

    if( !fn.IsAbsolute() )
        fn.MakeAbsolute();

    bool createNewDir = false;
    createNewDir = newProjectHook.GetCreateNewDir();

    if( createNewDir )
        fn.AppendDir( fn.GetName() );

    if( !fn.DirExists() && !fn.Mkdir() )
    {
        DisplayErrorMessage( m_frame, wxString::Format( _( "Folder '%s' could not be created.\n\n"
                                                           "Make sure you have write permissions and try again." ),
                                                        fn.GetPath() ) );
        return -1;
    }

    if( !fn.IsDirWritable() )
    {
        DisplayErrorMessage( m_frame, wxString::Format( _( "Insufficient permissions to write to folder '%s'." ),
                                                        fn.GetPath() ) );
        return -1;
    }

    std::vector< wxFileName > destFiles;

    if( selectedTemplate.GetDestinationFiles( fn, destFiles ) )
    {
        std::vector<wxFileName> overwrittenFiles;

        for( const wxFileName& file : destFiles )
        {
            if( file.FileExists() )
                overwrittenFiles.push_back( file );
        }

        if( !overwrittenFiles.empty() )
        {
            wxString extendedMsg = _( "Overwriting files:" ) + "\n";

            for( const wxFileName& file : overwrittenFiles )
                extendedMsg += "\n" + file.GetFullName();

            KIDIALOG msgDlg( m_frame, _( "Similar files already exist in the destination folder." ),
                             _( "Confirmation" ), wxOK | wxCANCEL | wxICON_WARNING );
            msgDlg.SetExtendedMessage( extendedMsg );
            msgDlg.SetOKLabel( _( "Overwrite" ) );
            msgDlg.DoNotShowCheckbox( __FILE__, __LINE__ );

            if( msgDlg.ShowModal() == wxID_CANCEL )
                return -1;
        }
    }

    wxString errorMsg;

    if( !selectedTemplate.CreateProject( fn, &errorMsg ) )
    {
        DisplayErrorMessage( m_frame, _( "A problem occurred creating new project from template." ), errorMsg );
        return -1;
    }

    // Update MRU list with the used template
    wxFileName templateDir = selectedTemplate.GetHtmlFile();
    templateDir.RemoveLastDir();
    wxString templatePath = templateDir.GetPath();

    settings->m_LastUsedTemplate = templatePath;

    // Add to front of recent templates, remove duplicates, trim to 5
    std::vector<wxString>& recentTemplates = settings->m_RecentTemplates;
    recentTemplates.erase( std::remove( recentTemplates.begin(), recentTemplates.end(), templatePath ),
                           recentTemplates.end() );
    recentTemplates.insert( recentTemplates.begin(), templatePath );

    if( recentTemplates.size() > 5 )
        recentTemplates.resize( 5 );

    m_frame->CreateNewProject( fn.GetFullPath() );
    m_frame->LoadProject( fn );
    return 0;
}


int KICAD_MANAGER_CONTROL::NewFromRepository( const TOOL_EVENT& aEvent )
{
    DIALOG_GIT_REPOSITORY dlg( m_frame, nullptr );

    dlg.SetTitle( _( "Clone Project from Git Repository" ) );

    int ret = dlg.ShowModal();

    if( ret != wxID_OK )
        return -1;

    wxString   project_name = dlg.GetRepoName();
    wxFileName pro = newProjectDirectory( &project_name, true );

    if( !pro.IsOk() )
        return -1;

    PROJECT_TREE_PANE *pane = static_cast<PROJECT_TREE_PANE*>( m_frame->GetToolCanvas() );


    GIT_CLONE_HANDLER cloneHandler( pane->m_TreeProject->GitCommon() );
    pane->m_TreeProject->GitCommon()->SetCancelled( false );

    cloneHandler.SetRemote( dlg.GetFullURL() );
    cloneHandler.SetClonePath( pro.GetPath() );
    cloneHandler.SetUsername( dlg.GetUsername() );
    cloneHandler.SetPassword( dlg.GetPassword() );
    cloneHandler.SetSSHKey( dlg.GetRepoSSHPath() );

    cloneHandler.SetProgressReporter( std::make_unique<WX_PROGRESS_REPORTER>( m_frame, _( "Clone Repository" ), 1,
                                                                              PR_NO_ABORT ) );

    if( !cloneHandler.PerformClone() )
    {
        DisplayErrorMessage( m_frame, cloneHandler.GetErrorString() );
        return -1;
    }

    std::vector<wxString> projects = cloneHandler.GetProjectDirs();

    if( projects.empty() )
    {
        DisplayErrorMessage( m_frame, _( "No project files were found in the repository." ) );
        return -1;
    }

    // Currently, we pick the first project file we find in the repository.
    // TODO: Look into spare checkout to allow the user to pick a partial repository
    wxString dest = pro.GetPath() + wxFileName::GetPathSeparator() + projects.front();
    m_frame->LoadProject( dest );

    KIPLATFORM::SECRETS::StoreSecret( dlg.GetRepoURL(), dlg.GetUsername(), dlg.GetPassword() );
    Prj().GetLocalSettings().m_GitRepoUsername = dlg.GetUsername();
    Prj().GetLocalSettings().m_GitSSHKey = dlg.GetRepoSSHPath();

    if( dlg.GetRepoType() == KIGIT_COMMON::GIT_CONN_TYPE::GIT_CONN_SSH )
        Prj().GetLocalSettings().m_GitRepoType = "ssh";
    else if( dlg.GetRepoType() == KIGIT_COMMON::GIT_CONN_TYPE::GIT_CONN_HTTPS )
        Prj().GetLocalSettings().m_GitRepoType = "https";
    else
        Prj().GetLocalSettings().m_GitRepoType = "local";

    return 0;
}


int KICAD_MANAGER_CONTROL::NewJobsetFile( const TOOL_EVENT& aEvent )
{
    wxString     default_dir = wxFileName( Prj().GetProjectFullName() ).GetPathWithSep();
    wxFileDialog dlg( m_frame, _( "Create New Jobset" ), default_dir, wxEmptyString, FILEEXT::JobsetFileWildcard(),
                      wxFD_SAVE | wxFD_OVERWRITE_PROMPT );

    KIPLATFORM::UI::AllowNetworkFileSystems( &dlg );

    if( dlg.ShowModal() == wxID_CANCEL )
        return -1;

    wxFileName jobsetFn( dlg.GetPath() );

    // Check if the file already exists
    bool fileExists = wxFileExists( jobsetFn.GetFullPath() );

    if( fileExists )
    {
        // Remove the existing file so that a new one can be created
        if( !wxRemoveFile( jobsetFn.GetFullPath() ) )
        {
            return -1;
        }
    }

    m_frame->OpenJobsFile( jobsetFn.GetFullPath(), true );

    return 0;
}




int KICAD_MANAGER_CONTROL::openProject( const wxString& aDefaultDir )
{
    wxString wildcard = FILEEXT::AllProjectFilesWildcard()
                        + "|" + FILEEXT::ProjectFileWildcard()
                        + "|" + FILEEXT::LegacyProjectFileWildcard();

    // Several projects can be selected: the first one is opened, the other ones are listed
    // in the project tree pane
    wxFileDialog dlg( m_frame, _( "Open Existing Project" ), aDefaultDir, wxEmptyString, wildcard,
                      wxFD_OPEN | wxFD_FILE_MUST_EXIST | wxFD_MULTIPLE );

    dlg.AddShortcut( PATHS::GetDefaultUserProjectsPath() );

    KIPLATFORM::UI::AllowNetworkFileSystems( &dlg );

    if( dlg.ShowModal() == wxID_CANCEL )
        return -1;

    wxArrayString         paths;
    std::vector<wxString> projects;

    dlg.GetPaths( paths );

    for( const wxString& path : paths )
    {
        wxFileName pro( path );

        if( !pro.IsAbsolute() )
            pro.MakeAbsolute();

        // You'd think wxFD_FILE_MUST_EXIST and the wild-cards would enforce these.  Sentry
        // indicates otherwise (at least on MSW).
        if( pro.Exists() && (   pro.GetExt() == FILEEXT::ProjectFileExtension
                             || pro.GetExt() == FILEEXT::LegacyProjectFileExtension ) )
        {
            projects.push_back( pro.GetFullPath() );
        }
    }

    if( projects.empty() )
        return -1;

    m_frame->LoadProject( wxFileName( projects.front() ) );

    if( projects.size() > 1 )
    {
        projects.erase( projects.begin() );
        m_frame->AddProjectsToTree( projects );
        m_frame->ReCreateTreePrj();
    }

    return 0;
}


int KICAD_MANAGER_CONTROL::OpenDemoProject( const TOOL_EVENT& aEvent )
{
    return openProject( PATHS::GetStockDemosPath() );
}


int KICAD_MANAGER_CONTROL::OpenProject( const TOOL_EVENT& aEvent )
{
    return openProject( m_frame->GetMruPath() );
}


int KICAD_MANAGER_CONTROL::OpenJobsetFile( const TOOL_EVENT& aEvent )
{
    wxString     default_dir = wxFileName( Prj().GetProjectFullName() ).GetPathWithSep();
    wxFileDialog dlg( m_frame, _( "Open Jobset" ), default_dir, wxEmptyString, FILEEXT::JobsetFileWildcard(),
                      wxFD_OPEN | wxFD_FILE_MUST_EXIST );

    KIPLATFORM::UI::AllowNetworkFileSystems( &dlg );

    if( dlg.ShowModal() == wxID_CANCEL )
        return -1;

    wxFileName jobsetFn( dlg.GetPath() );

    m_frame->OpenJobsFile( jobsetFn.GetFullPath(), true );

    return 0;
}


int KICAD_MANAGER_CONTROL::CloseProject( const TOOL_EVENT& aEvent )
{
    m_frame->CloseActiveProject();
    return 0;
}


int KICAD_MANAGER_CONTROL::LoadProject( const TOOL_EVENT& aEvent )
{
    if( aEvent.Parameter<wxString*>() )
        m_frame->LoadProject( wxFileName( *aEvent.Parameter<wxString*>() ) );
    return 0;
}


int KICAD_MANAGER_CONTROL::ArchiveProject( const TOOL_EVENT& aEvent )
{
    wxFileName fileName = m_frame->GetProjectFileName();

    fileName.SetExt( FILEEXT::ArchiveFileExtension );

    wxFileDialog dlg( m_frame, _( "Archive Project Files" ), fileName.GetPath(), fileName.GetFullName(),
                      FILEEXT::ZipFileWildcard(), wxFD_SAVE | wxFD_OVERWRITE_PROMPT );

    KIPLATFORM::UI::AllowNetworkFileSystems( &dlg );

    if( dlg.ShowModal() == wxID_CANCEL )
        return 0;

    wxFileName zipFile = dlg.GetPath();

    wxString currdirname = fileName.GetPathWithSep();
    wxDir dir( currdirname );

    if( !dir.IsOpened() )   // wxWidgets display a error message on issue.
        return 0;

    STATUSBAR_REPORTER reporter( m_frame->GetStatusBar(), 1 );
    PROJECT_ARCHIVER archiver;

    archiver.Archive( currdirname, zipFile.GetFullPath(), reporter, true, true );
    return 0;
}


int KICAD_MANAGER_CONTROL::UnarchiveProject( const TOOL_EVENT& aEvent )
{
    m_frame->UnarchiveFiles();
    return 0;
}


int KICAD_MANAGER_CONTROL::ExploreProject( const TOOL_EVENT& aEvent )
{
    // Open project directory in host OS's file explorer
    LaunchExternal( Prj().GetProjectPath() );
    return 0;
}

int KICAD_MANAGER_CONTROL::RestoreLocalHistory( const TOOL_EVENT& aEvent )
{
    m_frame->RestoreLocalHistory();
    return 0;
}


int KICAD_MANAGER_CONTROL::ToggleLocalHistory( const TOOL_EVENT& aEvent )
{
    m_frame->ToggleLocalHistory();
    return 0;
}


int KICAD_MANAGER_CONTROL::ViewDroppedViewers( const TOOL_EVENT& aEvent )
{
    if( aEvent.Parameter<wxString*>() )
        wxExecute( *aEvent.Parameter<wxString*>(), wxEXEC_ASYNC );

    return 0;
}



int KICAD_MANAGER_CONTROL::SaveProjectAs( const TOOL_EVENT& aEvent )
{
    wxString     msg;

    wxFileName   currentProjectFile( Prj().GetProjectFullName() );
    wxString     currentProjectDirPath = currentProjectFile.GetPath();
    wxString     currentProjectName = Prj().GetProjectName();

    wxString     default_dir = m_frame->GetMruPath();

    Prj().GetProjectFile().SaveToFile( currentProjectDirPath );
    Prj().GetLocalSettings().SaveToFile( currentProjectDirPath );

    if( default_dir == currentProjectDirPath
            || default_dir == currentProjectDirPath + wxFileName::GetPathSeparator() )
    {
        // Don't start within the current project
        wxFileName default_dir_fn( default_dir );
        default_dir_fn.RemoveLastDir();
        default_dir = default_dir_fn.GetPath();
    }

    wxFileDialog dlg( m_frame, _( "Save Project To" ), default_dir, wxEmptyString, wxEmptyString, wxFD_SAVE );

    dlg.AddShortcut( PATHS::GetDefaultUserProjectsPath() );

    KIPLATFORM::UI::AllowNetworkFileSystems( &dlg );

    if( dlg.ShowModal() == wxID_CANCEL )
        return -1;

    wxFileName newProjectDir( dlg.GetPath(), wxEmptyString );

    if( !newProjectDir.IsAbsolute() )
        newProjectDir.MakeAbsolute();

    if( wxDirExists( newProjectDir.GetFullPath() ) )
    {
        msg.Printf( _( "'%s' already exists." ), newProjectDir.GetFullPath() );
        DisplayErrorMessage( m_frame, msg );
        return -1;
    }

    if( !wxMkdir( newProjectDir.GetFullPath() ) )
    {
        DisplayErrorMessage( m_frame, wxString::Format( _( "Folder '%s' could not be created.\n\n"
                                                           "Please make sure you have sufficient permissions." ),
                                                        newProjectDir.GetPath() ) );
        return -1;
    }

    if( !newProjectDir.IsDirWritable() )
    {
        DisplayErrorMessage( m_frame, wxString::Format( _( "Insufficient permissions to write to folder '%s'." ),
                                                        newProjectDir.GetFullPath() ) );
        return -1;
    }

    const wxString&   newProjectDirPath = newProjectDir.GetFullPath();
    const wxString&   newProjectName = newProjectDir.GetDirs().Last();
    wxDir             currentProjectDir( currentProjectDirPath );

    PROJECT_TREE_TRAVERSER traverser( m_frame, currentProjectDirPath, currentProjectName,
                                     newProjectDirPath, newProjectName );

    currentProjectDir.Traverse( traverser );

    if( !traverser.GetErrors().empty() )
        DisplayErrorMessage( m_frame, traverser.GetErrors() );

    if( !traverser.GetNewProjectFile().FileExists() )
        m_frame->CreateNewProject( traverser.GetNewProjectFile() );

    m_frame->LoadProject( traverser.GetNewProjectFile() );

    return 0;
}


int KICAD_MANAGER_CONTROL::Refresh( const TOOL_EVENT& aEvent )
{
    m_frame->RefreshProjectTree();
    return 0;
}


int KICAD_MANAGER_CONTROL::UpdateMenu( const TOOL_EVENT& aEvent )
{
    ACTION_MENU*      actionMenu = aEvent.Parameter<ACTION_MENU*>();
    CONDITIONAL_MENU* conditionalMenu = dynamic_cast<CONDITIONAL_MENU*>( actionMenu );
    SELECTION         dummySel;

    if( conditionalMenu )
        conditionalMenu->Evaluate( dummySel );

    if( actionMenu )
        actionMenu->UpdateAll();

    return 0;
}


int KICAD_MANAGER_CONTROL::ShowPlayer( const TOOL_EVENT& aEvent )
{
    FRAME_T       playerType = aEvent.Parameter<FRAME_T>();
    KIWAY_PLAYER* player;

#ifdef __WXMSW__
    // The project manager shows the editors of the selected project in an editors window of
    // their own, in the instance of KiCad hosting the editors of that project
    if( !m_frame->IsEditorHostMode() )
    {
        if( playerType == FRAME_SCH_SYMBOL_EDITOR || playerType == FRAME_FOOTPRINT_EDITOR )
        {
            wxString project = m_frame->GetSelectedProjectFile();

            if( !project.empty() )
            {
                m_frame->OpenEditorsWindow( project, playerType == FRAME_SCH_SYMBOL_EDITOR
                                                             ? wxS( "lib-sym" )
                                                             : wxS( "lib-fp" ) );
                return 0;
            }

            m_frame->ShowLibraryEditors();
            return 0;
        }

        wxString project = m_frame->GetSelectedProjectFile();

        if( project.empty() )
        {
            if( playerType == FRAME_SCH )
                DisplayInfoMessage( m_frame, _( "Create (or open) a project to edit a schematic." ), wxEmptyString );
            else if( playerType == FRAME_PCB_EDITOR )
                DisplayInfoMessage( m_frame, _( "Create (or open) a project to edit a pcb." ), wxEmptyString );
            else
                DisplayInfoMessage( m_frame, _( "Create (or open) a project to edit it." ), wxEmptyString );

            return -1;
        }

        if( playerType == FRAME_SCH )
            m_frame->OpenEditorsWindow( project, wxS( "sch" ) );
        else if( playerType == FRAME_PCB_EDITOR )
            m_frame->OpenEditorsWindow( project, wxS( "pcb" ) );

        return 0;
    }
#endif

    if( playerType == FRAME_SCH && !m_frame->IsProjectActive() )
    {
        DisplayInfoMessage( m_frame, _( "Create (or open) a project to edit a schematic." ), wxEmptyString );
        return -1;
    }
    else if( playerType == FRAME_PCB_EDITOR && !m_frame->IsProjectActive() )
    {
        DisplayInfoMessage( m_frame, _( "Create (or open) a project to edit a pcb." ), wxEmptyString );
        return -1;
    }

    if( m_inShowPlayer )
        return -1;

    REENTRANCY_GUARD guard( &m_inShowPlayer );

    try
    {
        player = m_frame->Kiway().Player( playerType, true );
    }
    catch( const IO_ERROR& err )
    {
        wxLogError( _( "Application failed to load:\n" ) + err.What() );
        return -1;
    }

    if ( !player )
    {
        wxLogError( _( "Application cannot start." ) );
        return -1;
    }

    if( !player->IsVisible() )   // A hidden frame might not have the document loaded.
    {
        wxString filepath;

        if( playerType == FRAME_SCH )
        {
            wxFileName  kicad_schematic( m_frame->SchFileName() );
            wxFileName  legacy_schematic( m_frame->SchLegacyFileName() );

            if( !legacy_schematic.FileExists() || kicad_schematic.FileExists() )
                filepath = kicad_schematic.GetFullPath();
            else
                filepath = legacy_schematic.GetFullPath();
        }
        else if( playerType == FRAME_PCB_EDITOR )
        {
            wxFileName  kicad_board( m_frame->PcbFileName() );
            wxFileName  legacy_board( m_frame->PcbLegacyFileName() );

            if( !legacy_board.FileExists() || kicad_board.FileExists() )
                filepath = kicad_board.GetFullPath();
            else
                filepath = legacy_board.GetFullPath();
        }

        if( !filepath.IsEmpty() )
        {
            std::vector<wxString> file_list{ filepath };

            if( !player->OpenProjectFiles( file_list ) )
            {
                player->Destroy();
                return -1;
            }
        }

        wxBusyCursor busy;
        player->Show( true );
    }

    // Needed on Windows, other platforms do not use it, but it creates no issue
    if( player->IsIconized() )
        player->Iconize( false );

    player->Raise();

    // Raising the window does not set the focus on Linux.  This should work on
    // any platform.
    if( wxWindow::FindFocus() != player )
        player->SetFocus();

    // Save window state to disk now.  Don't wait around for a crash.
    if( Pgm().GetCommonSettings()->m_Session.remember_open_files
            && !player->GetCurrentFileName().IsEmpty()
            && Prj().GetLocalSettings().ShouldAutoSave() )
    {
        wxFileName rfn( player->GetCurrentFileName() );
        rfn.MakeRelativeTo( Prj().GetProjectPath() );

        WINDOW_SETTINGS windowSettings;
        player->SaveWindowSettings( &windowSettings );

        Prj().GetLocalSettings().SaveFileState( rfn.GetFullPath(), &windowSettings, true );
        Prj().GetLocalSettings().SaveToFile( Prj().GetProjectPath() );
    }

    return 0;
}


int KICAD_MANAGER_CONTROL::Execute( const TOOL_EVENT& aEvent )
{
    wxString execFile;
    wxString param;

    if( aEvent.IsAction( &KICAD_MANAGER_ACTIONS::viewGerbers ) )
        execFile = GERBVIEW_EXE;
    else if( aEvent.IsAction( &KICAD_MANAGER_ACTIONS::convertImage ) )
        execFile = BITMAPCONVERTER_EXE;
    else if( aEvent.IsAction( &KICAD_MANAGER_ACTIONS::showCalculator ) )
        execFile = PCB_CALCULATOR_EXE;
    else if( aEvent.IsAction( &KICAD_MANAGER_ACTIONS::editDrawingSheet ) )
        execFile = PL_EDITOR_EXE;
    else if( aEvent.IsAction( &KICAD_MANAGER_ACTIONS::openTextEditor ) )
        execFile = Pgm().GetTextEditor();
    else if( aEvent.IsAction( &KICAD_MANAGER_ACTIONS::editOtherSch ) )
        execFile = EESCHEMA_EXE;
    else if( aEvent.IsAction( &KICAD_MANAGER_ACTIONS::editOtherPCB ) )
        execFile = PCBNEW_EXE;
    else
        wxFAIL_MSG( "Execute(): unexpected request" );

    if( execFile.IsEmpty() )
        return 0;

    if( aEvent.Parameter<wxString*>() )
        param = *aEvent.Parameter<wxString*>();
    else if( aEvent.IsAction( &KICAD_MANAGER_ACTIONS::viewGerbers ) && m_frame->IsProjectActive() )
        param = m_frame->GetSelectedProjectPath();

    COMMON_CONTROL* commonControl = m_toolMgr->GetTool<COMMON_CONTROL>();
    return commonControl->Execute( execFile, param );
}


int KICAD_MANAGER_CONTROL::EditLibraries( const TOOL_EVENT& aEvent )
{
#ifdef __WXMSW__
    // The library editors are shown in their own window, in the instance of KiCad hosting them
    if( !m_frame->IsEditorHostMode() )
    {
        wxString project = m_frame->GetSelectedProjectFile();

        if( !project.empty() )
        {
            m_frame->OpenEditorsWindow( project, wxS( "lib" ) );
            return 0;
        }
    }
#endif

    m_frame->ShowLibraryEditors();

    return 0;
}


int KICAD_MANAGER_CONTROL::EditDrawingSheet( const TOOL_EVENT& aEvent )
{
#ifndef __WXMSW__
    // Only on Windows is the drawing sheet editor shown on a tab of the editors window:
    // elsewhere it stays a program of its own
    return Execute( aEvent );
#else
    // The project manager shows the drawing sheet editor in the editors window of the
    // selected project, in the instance of KiCad hosting the editors of that project
    if( !m_frame->IsEditorHostMode() )
    {
        wxString project = m_frame->GetSelectedProjectFile();

        if( !project.empty() )
        {
            m_frame->OpenEditorsWindow( project, wxS( "ds" ) );
            return 0;
        }
    }

    wxString file;

    if( aEvent.Parameter<wxString*>() )
        file = *aEvent.Parameter<wxString*>();

    KIWAY_PLAYER* player = nullptr;

    try
    {
        player = m_frame->Kiway().Player( FRAME_PL_EDITOR, true );
    }
    catch( const IO_ERROR& err )
    {
        wxLogError( _( "Application failed to load:\n" ) + err.What() );
        return -1;
    }

    if( !player )
    {
        wxLogError( _( "Application cannot start." ) );
        return -1;
    }

    if( !file.IsEmpty() && file != player->GetCurrentFileName() )
    {
        // The drawing sheet being edited is not thrown away: it may have unsaved changes
        if( player->IsContentModified() )
        {
            DisplayInfoMessage( m_frame, _( "The drawing sheet being edited has unsaved changes.\n"
                                            "Save or discard them before opening another one." ) );
        }
        else
        {
            std::vector<wxString> fileList{ file };

            if( !player->OpenProjectFiles( fileList ) )
                return -1;
        }
    }

    // Needed on Windows, other platforms do not use it, but it creates no issue
    if( player->IsIconized() )
        player->Iconize( false );

    player->Show( true );
    player->Raise();

    return 0;
#endif
}


int KICAD_MANAGER_CONTROL::ShowPluginManager( const TOOL_EVENT& aEvent )
{
    if( KIPLATFORM::POLICY::GetPolicyBool( POLICY_KEY_PCM ) == KIPLATFORM::POLICY::PBOOL::DISABLED )
    {
        // policy disables the plugin manager
        return 0;
    }

    // For some reason, after a click or a double click the bitmap button calling
    // PCM keeps the focus althougt the focus was not set to this button.
    // This hack force removing the focus from this button
    m_frame->SetFocus();
    wxSafeYield();

    if( !m_frame->GetPcm() )
        m_frame->CreatePCM();

    DIALOG_PCM pcm( m_frame, m_frame->GetPcm() );
    pcm.ShowModal();

    const std::unordered_set<PCM_PACKAGE_TYPE>& changed = pcm.GetChangedPackageTypes();

    if( changed.count( PCM_PACKAGE_TYPE::PT_PLUGIN ) || changed.count( PCM_PACKAGE_TYPE::PT_FAB ) )
    {
        std::string payload = "";
        m_frame->Kiway().ExpressMail( FRAME_PCB_EDITOR, MAIL_RELOAD_PLUGINS, payload );
    }

    KICAD_SETTINGS* settings = GetAppSettings<KICAD_SETTINGS>( "kicad" );

    if( changed.count( PCM_PACKAGE_TYPE::PT_LIBRARY )
        && ( settings->m_PcmLibAutoAdd || settings->m_PcmLibAutoRemove ) )
    {
        KIWAY& kiway = m_frame->Kiway();

        // Reset state containing global lib tables
        if( KIFACE* kiface = kiway.KiFACE( KIWAY::FACE_SCH, false ) )
            kiface->Reset();

        if( KIFACE* kiface = kiway.KiFACE( KIWAY::FACE_PCB, false ) )
            kiface->Reset();

        // Reload lib tables
        std::string payload = "";

        kiway.ExpressMail( FRAME_FOOTPRINT_EDITOR, MAIL_RELOAD_LIB, payload );
        kiway.ExpressMail( FRAME_FOOTPRINT_VIEWER, MAIL_RELOAD_LIB, payload );
        kiway.ExpressMail( FRAME_CVPCB, MAIL_RELOAD_LIB, payload );
        kiway.ExpressMail( FRAME_SCH_SYMBOL_EDITOR, MAIL_RELOAD_LIB, payload );
        kiway.ExpressMail( FRAME_SCH_VIEWER, MAIL_RELOAD_LIB, payload );
    }

    if( changed.count( PCM_PACKAGE_TYPE::PT_COLORTHEME ) )
        Pgm().GetSettingsManager().ReloadColorSettings();

    return 0;
}


int KICAD_MANAGER_CONTROL::ImportAltiumFile( const TOOL_EVENT& aEvent )
{
    m_frame->SetFocus();
    wxSafeYield();

    const wxString wildcard =
            _( "所有支持的 Altium 格式" )
            + wxS( " (*.IntLib;*.SchLib;*.PcbLib;*.SchDoc;*.PcbDoc;*.PrjPcb;*.CSPcbDoc;*.CMPcbDoc;*.SWPcbDoc)"
                   "|*.IntLib;*.intlib;*.SchLib;*.schlib;*.PcbLib;*.pcblib;*.SchDoc;*.schdoc;"
                   "*.PcbDoc;*.pcbdoc;*.PrjPcb;*.prjpcb;*.CSPcbDoc;*.cspcbdoc;*.CMPcbDoc;*.cmpcbdoc;"
                   "*.SWPcbDoc;*.swpcbdoc|" )
            + _( "Altium 集成库" ) + wxS( " (*.IntLib)|*.IntLib;*.intlib|" )
            + _( "Altium 符号库" ) + wxS( " (*.SchLib)|*.SchLib;*.schlib|" )
            + _( "Altium 封装库" ) + wxS( " (*.PcbLib)|*.PcbLib;*.pcblib|" )
            + _( "Altium 原理图" ) + wxS( " (*.SchDoc)|*.SchDoc;*.schdoc|" )
            + _( "Altium PCB" ) + wxS( " (*.PcbDoc)|*.PcbDoc;*.pcbdoc|" )
            + _( "Altium 工程" ) + wxS( " (*.PrjPcb)|*.PrjPcb;*.prjpcb|" )
            + _( "所有文件" ) + wxS( " (*.*)|*.*" );

    wxFileDialog fileDlg( m_frame, _( "Altium Designer转换" ), m_frame->GetMruPath(), wxEmptyString,
                          wildcard, wxFD_OPEN | wxFD_FILE_MUST_EXIST | wxFD_MULTIPLE );

    wxArrayString inputPaths;

    if( fileDlg.ShowModal() == wxID_CANCEL )
        return 0;

    fileDlg.GetPaths( inputPaths );

    if( inputPaths.IsEmpty() )
        return 0;

    m_frame->SetMruPath( wxFileName( inputPaths[0] ).GetPath() );

    // Converted libraries belong in KiCad's own library folders, not next to the
    // source Altium files.  Resolve the configured versioned env vars and create
    // the folders once for the whole selection.
    const ENV_VAR_MAP& envVars = Pgm().GetLocalEnvVariables();

    auto resolveLibDir = [&envVars]( const wxString& aBaseName,
                                     const wxString& aFallback ) -> wxString
    {
        std::optional<wxString> configured =
                ENV_VAR::GetVersionedEnvVarValue( envVars, aBaseName );

        wxString dir = configured.value_or( aFallback );

        if( !dir.IsEmpty() && !wxDirExists( dir ) )
            wxFileName::Mkdir( dir, wxS_DIR_DEFAULT, wxPATH_MKDIR_FULL );

        return dir;
    };

    const wxString symOutDir = resolveLibDir( wxS( "SYMBOL_DIR" ),
                                               PATHS::GetStockSymbolsPath() );
    const wxString fpOutDir = resolveLibDir( wxS( "FOOTPRINT_DIR" ),
                                              PATHS::GetStockFootprintsPath() );

    const wxString symTablePath = wxFileName( symOutDir, wxS( "sym-lib-table" ) ).GetFullPath();
    const wxString fpTablePath  = wxFileName( fpOutDir, wxS( "fp-lib-table" ) ).GetFullPath();

    KIWAY& kiway = m_frame->Kiway();

    // Converted libraries are registered in chained tables, not in the global
    // table shown in Preferences -> Manage Libraries.
    auto addLib = [&]( LIBRARY_TABLE_TYPE aType, const wxString& aTablePath,
                       const wxString& aUri, const wxString& aLibName,
                       bool& aExisting, bool& aError ) -> bool
    {
        wxFileName tableFn( aTablePath );

        if( !tableFn.FileExists() )
        {
            const wxString stockTable = LIBRARY_MANAGER::StockTablePath( aType );

            if( !wxFileExists( stockTable ) || !wxCopyFile( stockTable, aTablePath ) )
            {
                aError = true;
                return false;
            }
        }

        LIBRARY_TABLE table( tableFn, LIBRARY_TABLE_SCOPE::GLOBAL, aType );

        if( !table.IsOk() )
        {
            aError = true;
            return false;
        }

        if( table.HasRow( aLibName ) )
        {
            aExisting = true;
            return false;
        }

        LIBRARY_TABLE_ROW& row = table.InsertRow();
        row.SetNickname( aLibName );
        row.SetURI( aUri );
        row.SetType( wxT( "KiCad" ) );
        row.SetDescription( _( "Converted from Altium library" ) );

        if( !table.Save().has_value() )
        {
            aError = true;
            return false;
        }

        return true;
    };

    wxString            summary;
    bool                hadWarnings = false;
    bool                anyAdded = false;
    bool                anyExisting = false;
    bool                tableError = false;
    std::set<wxString>  processedLibNames;
    std::set<wxString>  pinnedSymbolLibs;
    std::set<wxString>  pinnedFootprintLibs;

    for( const wxString& inputPath : inputPaths )
    {
        const wxString fileLabel = wxFileName( inputPath ).GetFullName();
        const wxString ext = wxFileName( inputPath ).GetExt().Lower();

        // Project / schematic / board files: convert into a KiCad project folder.
        if( ext == wxS( "prjpcb" ) || ext == wxS( "schdoc" ) || ext == wxS( "pcbdoc" )
            || ext == wxS( "cspcbdoc" ) || ext == wxS( "cmpcbdoc" ) || ext == wxS( "swpcbdoc" ) )
        {
            m_frame->ImportNonKiCadProjectFromPath( inputPath, { "SchDoc" },
                                                    { "PcbDoc", "CSPcbDoc", "CMPcbDoc", "SWPcbDoc" },
                                                    SCH_IO_MGR::SCH_ALTIUM,
                                                    PCB_IO_MGR::ALTIUM_DESIGNER );
            summary << wxString::Format( _( "已提交转换工程/原理图/PCB文件: %s\n" ), fileLabel );
            continue;
        }

        if( ext != wxS( "intlib" ) && ext != wxS( "schlib" ) && ext != wxS( "pcblib" ) )
        {
            summary << wxString::Format( _( "跳过不支持的文件 %s（类型: .%s）\n" ),
                                         fileLabel, ext );
            hadWarnings = true;
            continue;
        }

        const bool doSym = ( ext == wxS( "intlib" ) || ext == wxS( "schlib" ) );
        const bool doFp = ( ext == wxS( "intlib" ) || ext == wxS( "pcblib" ) );

        wxFileName srcFn( inputPath );
        const wxString libName = srcFn.GetName();

        if( libName.IsEmpty() )
        {
            summary << wxString::Format( _( "跳过无法确定为库名的文件: %s\n" ), fileLabel );
            hadWarnings = true;
            continue;
        }

        if( !processedLibNames.insert( libName ).second )
        {
            summary << wxString::Format( _( "跳过重复库名 %s（文件: %s）\n" ),
                                         libName, fileLabel );
            hadWarnings = true;
            continue;
        }

        wxFileName symFn( symOutDir, libName + wxS( ".kicad_sym" ) );
        symFn.MakeAbsolute();
        const wxString symPath = symFn.GetFullPath();

        wxFileName fpFn( fpOutDir, libName + wxS( ".pretty" ) );
        fpFn.MakeAbsolute();
        const wxString fpPath = fpFn.GetFullPath();

        wxString existing;

        if( doSym && wxFileExists( symPath ) )
            existing << wxS( "\n" ) << symPath;

        if( doFp && wxDirExists( fpPath ) )
            existing << wxS( "\n" ) << fpPath;

        if( !existing.IsEmpty() )
        {
            wxString msg = wxString::Format( _( "以下目标已存在:\n%s\n\n是否覆盖?" ), existing );
            wxMessageDialog confirm( m_frame, msg, _( "确认覆盖" ),
                                     wxYES_NO | wxNO_DEFAULT | wxICON_WARNING );
            confirm.SetYesNoLabels( _( "覆盖" ), _( "取消" ) );

            if( confirm.ShowModal() != wxID_YES )
            {
                summary << wxString::Format( _( "已跳过 %s（取消覆盖）\n" ), fileLabel );
                hadWarnings = true;
                continue;
            }

            if( doSym && wxFileExists( symPath ) )
                wxRemoveFile( symPath );

            if( doFp && wxDirExists( fpPath ) )
                wxFileName::Rmdir( fpPath, wxPATH_RMDIR_RECURSIVE );
        }

        WX_STRING_REPORTER reporter;

        JOB_SYM_UPGRADE symJob;
        symJob.m_libraryPath = inputPath;
        symJob.m_outputLibraryPath = symPath;

        JOB_FP_UPGRADE fpJob;
        fpJob.m_libraryPath = inputPath;
        fpJob.m_outputLibraryPath = fpPath;

        int symCode = CLI::EXIT_CODES::ERR_UNKNOWN;
        int fpCode = CLI::EXIT_CODES::ERR_UNKNOWN;

        {
            WX_PROGRESS_REPORTER progress( m_frame,
                                           wxString::Format( _( "Altium 库转换: %s" ), fileLabel ),
                                           ( doSym && doFp ) ? 2 : 1, PR_NO_ABORT );

            if( doSym )
            {
                symCode = kiway.ProcessJob( KIWAY::FACE_SCH, &symJob, &reporter, &progress );

                if( doFp )
                    progress.AdvancePhase( _( "正在转换封装库..." ) );
            }

            if( doFp )
                fpCode = kiway.ProcessJob( KIWAY::FACE_PCB, &fpJob, &reporter, &progress );
        }

        const bool symOk = !doSym || ( symCode == CLI::EXIT_CODES::OK );
        const bool fpOk = !doFp || ( fpCode == CLI::EXIT_CODES::OK );

        const int symCount = ( doSym && symOk ) ? countConvertedSymbols( symPath ) : 0;
        const int fpCount = ( doFp && fpOk ) ? countConvertedFootprints( fpPath ) : 0;

        bool symAdded = false;
        bool fpAdded = false;
        bool fileExisting = false;
        bool fileTableError = false;

        if( doSym && symOk )
        {
            symAdded = addLib( LIBRARY_TABLE_TYPE::SYMBOL, symTablePath, symPath, libName,
                               fileExisting, fileTableError );
        }

        if( doFp && fpOk )
        {
            fpAdded = addLib( LIBRARY_TABLE_TYPE::FOOTPRINT, fpTablePath, fpPath, libName,
                              fileExisting, fileTableError );
        }

        if( symAdded || fileExisting )
            pinnedSymbolLibs.insert( libName );

        if( fpAdded || fileExisting )
            pinnedFootprintLibs.insert( libName );

        anyAdded |= symAdded || fpAdded;
        anyExisting |= fileExisting;
        tableError |= fileTableError;

        summary << wxS( "\n" ) << fileLabel << wxS( ":\n" );

        if( doSym )
        {
            if( symOk )
                summary << wxString::Format( _( "符号库: %s（%d 个符号）\n" ), symPath, symCount );
            else
                summary << wxString::Format( _( "符号库转换失败: %s\n" ), symPath );
        }

        if( doFp )
        {
            if( fpOk )
                summary << wxString::Format( _( "封装库: %s（%d 个封装）\n" ), fpPath, fpCount );
            else
                summary << wxString::Format( _( "封装库转换失败: %s\n" ), fpPath );
        }

        if( symAdded || fpAdded )
            summary << _( "已写入 KiCad 库链式表。\n" );

        if( fileExisting )
            summary << _( "库名已存在于库链式表，未重复添加。\n" );

        if( fileTableError )
            summary << _( "写入库链式表时出错。\n" );

        if( !symOk || !fpOk )
        {
            hadWarnings = true;
            wxString details = reporter.GetMessages();

            if( !details.IsEmpty() )
                summary << wxS( "\n" ) << details;
        }
    }

    if( !pinnedSymbolLibs.empty() || !pinnedFootprintLibs.empty() )
    {
        COMMON_SETTINGS* cfg = Pgm().GetCommonSettings();

        auto pinLibs = []( std::vector<wxString>& aPinned,
                           const std::set<wxString>& aNames )
        {
            for( const wxString& name : aNames )
            {
                if( std::find( aPinned.begin(), aPinned.end(), name ) == aPinned.end() )
                    aPinned.push_back( name );
            }
        };

        pinLibs( cfg->m_Session.pinned_symbol_libs, pinnedSymbolLibs );
        pinLibs( cfg->m_Session.pinned_fp_libs, pinnedFootprintLibs );
        cfg->SaveToFile( Pgm().GetSettingsManager().GetPathForSettingsFile( cfg ) );
    }

    if( anyAdded || !pinnedSymbolLibs.empty() || !pinnedFootprintLibs.empty() )
    {
        Pgm().GetLibraryManager().LoadGlobalTables(
                { LIBRARY_TABLE_TYPE::SYMBOL, LIBRARY_TABLE_TYPE::FOOTPRINT } );

        // This is the same preload used at startup.  It repopulates the library
        // adapters and sends MAIL_RELOAD_LIB to open editor/viewer frames once
        // loading finishes, so converted libraries appear without a restart.
        m_frame->PreloadAllLibraries();

        // Refresh frames that do not receive MAIL_RELOAD_LIB from the preload.
        std::string payload;
        kiway.ExpressMail( FRAME_FOOTPRINT_VIEWER, MAIL_RELOAD_LIB, payload );

        summary << _( "\n已重新加载 KiCad 符号库和封装库列表。\n" );
    }

    if( !pinnedSymbolLibs.empty() || !pinnedFootprintLibs.empty() )
        summary << _( "已将转换后的库置顶并添加星标。\n" );

    if( anyExisting )
        summary << _( "部分库名已存在于库链式表，未重复添加。\n" );

    if( tableError )
    {
        hadWarnings = true;
        summary << _( "写入库链式表时出错。\n" );
    }

    if( summary.IsEmpty() )
        summary << _( "未选择可转换的文件。\n" );

    wxMessageBox( summary, _( "Altium Designer转换" ),
                  wxOK | ( hadWarnings ? wxICON_WARNING : wxICON_INFORMATION ), m_frame );

    return 0;
}

void KICAD_MANAGER_CONTROL::setTransitions()
{
    Go( &KICAD_MANAGER_CONTROL::NewProject,         KICAD_MANAGER_ACTIONS::newProject.MakeEvent() );
    Go( &KICAD_MANAGER_CONTROL::NewFromRepository,  KICAD_MANAGER_ACTIONS::newFromRepository.MakeEvent() );
    Go( &KICAD_MANAGER_CONTROL::NewJobsetFile,      KICAD_MANAGER_ACTIONS::newJobsetFile.MakeEvent() );
    Go( &KICAD_MANAGER_CONTROL::OpenDemoProject,    KICAD_MANAGER_ACTIONS::openDemoProject.MakeEvent() );
    Go( &KICAD_MANAGER_CONTROL::OpenProject,        KICAD_MANAGER_ACTIONS::openProject.MakeEvent() );
    Go( &KICAD_MANAGER_CONTROL::OpenJobsetFile,     KICAD_MANAGER_ACTIONS::openJobsetFile.MakeEvent() );
    Go( &KICAD_MANAGER_CONTROL::CloseProject,       KICAD_MANAGER_ACTIONS::closeProject.MakeEvent() );
    Go( &KICAD_MANAGER_CONTROL::SaveProjectAs,      ACTIONS::saveAs.MakeEvent() );
    Go( &KICAD_MANAGER_CONTROL::LoadProject,        KICAD_MANAGER_ACTIONS::loadProject.MakeEvent() );
    Go( &KICAD_MANAGER_CONTROL::ViewDroppedViewers, KICAD_MANAGER_ACTIONS::viewDroppedGerbers.MakeEvent() );

    Go( &KICAD_MANAGER_CONTROL::ArchiveProject,     KICAD_MANAGER_ACTIONS::archiveProject.MakeEvent() );
    Go( &KICAD_MANAGER_CONTROL::UnarchiveProject,   KICAD_MANAGER_ACTIONS::unarchiveProject.MakeEvent() );
    Go( &KICAD_MANAGER_CONTROL::ExploreProject,     KICAD_MANAGER_ACTIONS::openProjectDirectory.MakeEvent() );
    Go( &KICAD_MANAGER_CONTROL::RestoreLocalHistory, KICAD_MANAGER_ACTIONS::restoreLocalHistory.MakeEvent() );
    Go( &KICAD_MANAGER_CONTROL::ToggleLocalHistory, KICAD_MANAGER_ACTIONS::showLocalHistory.MakeEvent() );

    Go( &KICAD_MANAGER_CONTROL::Refresh,            ACTIONS::zoomRedraw.MakeEvent() );
    Go( &KICAD_MANAGER_CONTROL::UpdateMenu,         ACTIONS::updateMenu.MakeEvent() );

    Go( &KICAD_MANAGER_CONTROL::ShowPlayer,         KICAD_MANAGER_ACTIONS::editSchematic.MakeEvent() );
    Go( &KICAD_MANAGER_CONTROL::ShowPlayer,         KICAD_MANAGER_ACTIONS::editSymbols.MakeEvent() );
    Go( &KICAD_MANAGER_CONTROL::ShowPlayer,         KICAD_MANAGER_ACTIONS::editPCB.MakeEvent() );
    Go( &KICAD_MANAGER_CONTROL::ShowPlayer,         KICAD_MANAGER_ACTIONS::editFootprints.MakeEvent() );
    Go( &KICAD_MANAGER_CONTROL::Execute,            KICAD_MANAGER_ACTIONS::viewGerbers.MakeEvent() );
    Go( &KICAD_MANAGER_CONTROL::Execute,            KICAD_MANAGER_ACTIONS::convertImage.MakeEvent() );
    Go( &KICAD_MANAGER_CONTROL::Execute,            KICAD_MANAGER_ACTIONS::showCalculator.MakeEvent() );
    Go( &KICAD_MANAGER_CONTROL::EditDrawingSheet,   KICAD_MANAGER_ACTIONS::editDrawingSheet.MakeEvent() );
    Go( &KICAD_MANAGER_CONTROL::EditLibraries,      KICAD_MANAGER_ACTIONS::editLibraries.MakeEvent() );
    Go( &KICAD_MANAGER_CONTROL::Execute,            KICAD_MANAGER_ACTIONS::openTextEditor.MakeEvent() );

    Go( &KICAD_MANAGER_CONTROL::Execute,            KICAD_MANAGER_ACTIONS::editOtherSch.MakeEvent() );
    Go( &KICAD_MANAGER_CONTROL::Execute,            KICAD_MANAGER_ACTIONS::editOtherPCB.MakeEvent() );

    Go( &KICAD_MANAGER_CONTROL::ShowPluginManager,  KICAD_MANAGER_ACTIONS::showPluginManager.MakeEvent() );
    Go( &KICAD_MANAGER_CONTROL::ImportAltiumFile,   KICAD_MANAGER_ACTIONS::importAltiumFile.MakeEvent() );
}
