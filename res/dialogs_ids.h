// dialogs_ids.h - IDs for dialogs.rc2 (T13). Reserved ID range: 1000-1999.
#pragma once

#ifndef IDC_STATIC
#define IDC_STATIC                      -1
#endif

// ---- dialog templates ----
#define IDD_SETTINGS                    1000
#define IDD_SEARCHFOLDERS               1001
#define IDD_PROPERTIES                  1002
#define IDD_ABOUT                       1003

// ---- Settings ----
#define IDC_SET_TREE_CHILD              1010
#define IDC_SET_TREE_DIRECT             1011
#define IDC_SET_TREE_RECURSIVE          1012
#define IDC_SET_UNDECORATE              1013
#define IDC_SET_FULLPATHS               1014
#define IDC_SET_FONT_TEXT               1015
#define IDC_SET_FONT_CHOOSE             1016
#define IDC_SET_FONT_DEFAULT            1017
#define IDC_SET_VIEWER_EDIT             1018
#define IDC_SET_VIEWER_BROWSE           1019

// ---- Search Folders ----
#define IDC_SF_LIST                     1030
#define IDC_SF_ADD                      1031
#define IDC_SF_REMOVE                   1032
#define IDC_SF_UP                       1033
#define IDC_SF_DOWN                     1034
#define IDC_SF_WORKDIR_LABEL            1035
#define IDC_SF_WORKDIR_EDIT             1036
#define IDC_SF_WORKDIR_BROWSE           1037
#define IDC_SF_HINT                     1038

// ---- Properties ----
#define IDC_PROP_LIST                   1050
#define IDC_PROP_COPY                   1051
#define IDC_PROP_PATH                   1052

// ---- About ----
#define IDC_ABOUT_TITLE                 1070
#define IDC_ABOUT_VERSION               1071
#define IDC_ABOUT_INFO                  1072
#define IDC_ABOUT_INI                   1073
// T31a: dependency tree icon legend (owner-drawn statics, consecutive)
#define IDC_ABOUT_LEG_EXE               1074
#define IDC_ABOUT_LEG_DLL               1075
#define IDC_ABOUT_LEG_KNOWNDLL          1076
#define IDC_ABOUT_LEG_APISET            1077
#define IDC_ABOUT_LEG_SXS               1078
#define IDC_ABOUT_LEG_DOTNET            1079
#define IDC_ABOUT_LEG_MISSING           1080
#define IDC_ABOUT_LEG_MISMATCH          1081
#define IDC_ABOUT_LEG_BADPE             1082
#define IDC_ABOUT_LEG_CYCLE             1083
#define IDC_ABOUT_LEG_SEEN              1084
#define IDC_ABOUT_LEG_DELAY             1085
