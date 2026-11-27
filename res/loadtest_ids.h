// loadtest_ids.h - IDs for loadtest.rc2. Owned by T15.
// Reserved ID range: 3000-3999.
#pragma once

#define IDD_LOADTEST            3000
#define IDC_LT_TARGET           3001
#define IDC_LT_CHILD            3002
#define IDC_LT_STATUS           3003
#define IDC_LT_REPORT           3004
#define IDC_LT_COPY             3005
#define IDC_LT_TARGET_LABEL     3006
#define IDC_LT_CHILD_LABEL      3007
// T29c: break on entry (progress dialog: break info line + Copy PID; hidden unless the option is on)
#define IDC_LT_BREAK            3008
#define IDC_LT_COPYPID          3009
// T29c: confirmation dialog shown before the test (replaces the MessageBox; caption "Dependencies - Load Test")
#define IDD_LOADTEST_CONFIRM    3010
#define IDC_LTC_ICON            3011
#define IDC_LTC_TEXT            3012
#define IDC_LTC_BREAK           3013
#define IDC_LTC_BREAK_NOTE      3014
// T30a: "Wait up to [n] seconds (1-3600)" row (enabled only while the option is checked for a DLL)
#define IDC_LTC_WAIT_LABEL      3015
#define IDC_LTC_WAIT            3016
#define IDC_LTC_WAIT_SPIN       3017
#define IDC_LTC_WAIT_RANGE      3018
