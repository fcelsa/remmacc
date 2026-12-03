#ifndef REMMACC_RESOURCE_H
#define REMMACC_RESOURCE_H

#define IDI_APP            1

/* menu / toolbar commands */
#define ID_CONNECT         1001
#define ID_DISCONNECT      1002
#define ID_EXIT            1003
#define ID_SCALE_FIRST     1050      /* 1050..1056: see k_scales[] in main.c */
#define ID_SCALE_LAST      1056
#define ID_SCALE_AUTO      1058      /* Mac-side scaling follows the window */
#define ID_FILTER_BICUBIC  1080
#define ID_FILTER_BILINEAR 1081
#define ID_FILTER_NEAREST  1082
#define ID_WHEEL_FIRST     1090      /* 1090..1093: see k_wheel[] in main.c */
#define ID_WHEEL_LAST      1093
#define ID_QUAL_ADAPTIVE   1060
#define ID_QUAL_THOUSANDS  1061
#define ID_QUAL_FULL       1062
#define ID_IMGQ_FIRST      1100      /* 1100..1102: image quality of the server's video (SRVS_QUALITY_*) */
#define ID_TRANSPORT_FIRST 1104      /* 1104..1105: video transport with the server (SRVS_TRANSPORT_*) */
#define ID_FOCUS_ANIM      1110
#define ID_INPUT_FIRST     1111      /* while typing, the caret area first */
#define ID_SLOW_SCALE      1112      /* Auto: smaller picture from the Mac on a slow link */
#define ID_SRV_PAIR        1114      /* pair the remmacc server (string from the clipboard) */
#define ID_SRV_FORGET      1115      /* forget the remmacc server of this host */
#define ID_SRV_VIDEO       1116      /* picture and input from the remmacc server when paired */
#define ID_BAR_PIN         1120      /* full-screen bar: keep visible */
#define ID_MINIMIZE        1121
#define ID_BAR_AUTO        1122      /* full-screen bar: show at the top edge */
#define ID_MENU            1130      /* the bar's "⋯" menu */
#define ID_DISPLAYS        1131      /* remote display picker */
#define ID_DISPLAY_FIRST   1140      /* 1140..1164: one per remote display */
#define ID_DISPLAY_LAST    1164
#define ID_FS_ON_CONNECT   1170      /* go full screen once connected */
#define ID_FSMON_AUTO      1171      /* full screen on the window's monitor */
#define ID_FSMON_FIRST     1172      /* 1172..1178: a given PC monitor */
#define ID_CLIPBOARD       1180      /* clipboard shared with the Mac */
#define ID_AUDIO_PC        1182      /* the Mac's sound on the PC only */
#define ID_AUDIO_BOTH      1183      /* on the PC and on the Mac */
#define ID_AUDIO_OFF       1184
#define ID_FILES           1185      /* the file-transfer window */
#define ID_SHOT            1186      /* screenshot of the Mac (step 4a) */
#define ID_FULLSCREEN      1010
#define ID_FIT_WINDOW      1014
#define ID_REFRESH         1015
#define ID_SWAP_CTRL_CMD   1020
#define ID_CAPTURE_KEYS    1021
#define ID_VIEW_ONLY       1022
#define ID_SEND_CMD_TAB    1030
#define ID_SEND_CMD_SPACE  1031
#define ID_SEND_FORCE_QUIT 1032
#define ID_SEND_MISSION    1033
#define ID_SEND_CMD_Q      1034
#define ID_SEND_LOCK       1035
#define ID_ABOUT           1040

#endif
