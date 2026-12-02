// copydeps_ids.h - IDs for copydeps.rc2 (T21: "Copy All Dependencies to Folder").
// Reserved ID range: 5000-5099.
#pragma once

#define IDD_COPYDEPS            5000
#define IDC_CD_SOURCE_LABEL     5001
#define IDC_CD_SOURCE           5002
#define IDC_CD_FOLDER_LABEL     5003
#define IDC_CD_FOLDER           5004
#define IDC_CD_BROWSE           5005
#define IDC_CD_SYSTEM           5006
#define IDC_CD_ROOT             5007
#define IDC_CD_DELAY            5008
#define IDC_CD_CONFLICT_GROUP   5009
#define IDC_CD_SKIP             5010
#define IDC_CD_OVERWRITE        5011
#define IDC_CD_RENAME           5012
#define IDC_CD_PREVIEW          5013
#define IDC_CD_STATUS           5014
#define IDC_CD_PROGRESS         5015
#define IDC_CD_REPORT           5016
#define IDC_CD_COPYREPORT       5017
#define IDC_CD_VCRUNTIME        5018   // T32a: "Include VC/MFC runtime libraries" (default on)
// VC++ runtime choice dialog (VcRuntimeSets.cpp): shown when several versions of the VC++ 14.x runtime can be copied
#define IDD_COPYDEPS_VCSET      5030
#define IDC_CDV_INFO            5031   // explanation above the list (static)
#define IDC_CDV_LIST            5032   // the candidate sets (ListView, report, single selection)
#define IDC_CDV_DETAIL          5033   // details of the selected set (read-only multi-line edit)
