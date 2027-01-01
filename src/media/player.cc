// HTML5 <audio>/<video> media playback controller built on krnl/lib/media
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "media/player.h"

#include "media/media_types.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <time.h>

#ifdef BRWSR_KRNL
namespace std {
using ::cbrt;
} // namespace std
#endif

#include "core/memory_profile.h"
#include "core/thread_pool.h"
#include "core/url.h"
#include "media/media.h"
#include "net/http.h"

#ifndef BRWSR_KRNL
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#endif

namespace brwsr {

namespace {

double mono_seconds() {
    struct timespec ts{};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<double>(ts.tv_sec) + ts.tv_nsec * 1e-9;
}

int64_t mono_ms() {
    struct timespec ts{};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000 + static_cast<int64_t>(ts.tv_nsec / 1000000);
}

constexpr int64_t kEagerLoadVideoMs       = 80;
constexpr int64_t kEagerAppendVideoMs     = 50;
constexpr int64_t kTickDecodeVideoMs      = 25;
constexpr int64_t kAsyncVideoChunkMs      = 40;
constexpr int64_t kSeekDecodeVideoMs      = 60;
constexpr int64_t kEagerAudioDecodeMs     = 30;
constexpr int64_t kAsyncAudioChunkMs      = 16;
constexpr int64_t kSyncAudioRescueMs      = 6;

// Bounded memory limits for infinite live HTTP audio streams (Icecast/Shoutcast)
constexpr size_t   kLiveMaxInputBytes      = 256u * 1024u;     // 256 KiB rolling encoded input cap
constexpr uint32_t kLiveOutRate            = 48000u;
constexpr uint32_t kLiveOutChannels        = 2u;
constexpr size_t   kLiveMaxPcmFrames       = 48000u * 6u;      // 6.0 s max buffered PCM (~2.3 MB)
#ifndef BRWSR_KRNL
constexpr size_t   kLiveBackpressureFrames = 48000u * 4u;      // 4.0 s backpressure pause threshold
constexpr size_t   kLiveResumeFrames       = 48000u * 3u;      // 3.0 s backpressure resume threshold
#endif

bool ascii_contains_icase(std::string_view hay, std::string_view needle) {
    if (needle.empty()) return true;
    if (needle.size() > hay.size()) return false;
    auto lo = [](char c) -> char {
        return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
    };
    for (size_t i = 0; i + needle.size() <= hay.size(); ++i) {
        bool ok = true;
        for (size_t j = 0; j < needle.size(); ++j) {
            if (lo(hay[i + j]) != lo(needle[j])) { ok = false; break; }
        }
        if (ok) return true;
    }
    return false;
}

// ============================================================================
// Native Zero-Dependency MPEG-1 / MPEG-2 / MPEG-2.5 Layer III (MP3) Decoder
// ISO/IEC 11172-3 & ISO/IEC 13818-3 (streaming-safe, big-endian & krnl safe)
// ============================================================================
namespace mp3_iso {

constexpr float kPi = 3.14159265358979323846f;
constexpr float kInvSqrt2 = 0.70710678118654752440f;

// ISO/IEC 11172-3 Table B.3 half polyphase synthesis window (257 coefficients, scaled by 2^16)
constexpr int32_t kEnwindow[257] = {
       0,    -1,    -1,    -1,    -1,    -1,    -1,    -2,
      -2,    -2,    -2,    -3,    -3,    -4,    -4,    -5,
      -5,    -6,    -7,    -7,    -8,    -9,   -10,   -11,
     -13,   -14,   -16,   -17,   -19,   -21,   -24,   -26,
     -29,   -31,   -35,   -38,   -41,   -45,   -49,   -53,
     -58,   -63,   -68,   -73,   -79,   -85,   -91,   -97,
    -104,  -111,  -117,  -125,  -132,  -139,  -147,  -154,
    -161,  -169,  -176,  -183,  -190,  -196,  -202,  -208,
     213,   218,   222,   225,   227,   228,   228,   227,
     224,   221,   215,   208,   200,   189,   177,   163,
     146,   127,   106,    83,    57,    29,    -2,   -36,
     -72,  -111,  -153,  -197,  -244,  -294,  -347,  -401,
    -459,  -519,  -581,  -645,  -711,  -779,  -848,  -919,
    -991, -1064, -1137, -1210, -1283, -1356, -1428, -1498,
   -1567, -1634, -1698, -1759, -1817, -1870, -1919, -1962,
   -2001, -2032, -2057, -2075, -2085, -2087, -2080, -2063,
    2037,  2000,  1952,  1893,  1822,  1739,  1644,  1535,
    1414,  1280,  1131,   970,   794,   605,   402,   185,
     -45,  -288,  -545,  -814, -1095, -1388, -1692, -2006,
   -2330, -2663, -3004, -3351, -3705, -4063, -4425, -4788,
   -5153, -5517, -5879, -6237, -6589, -6935, -7271, -7597,
   -7910, -8209, -8491, -8755, -8998, -9219, -9416, -9585,
   -9727, -9838, -9916, -9959, -9966, -9935, -9863, -9750,
   -9592, -9389, -9139, -8840, -8492, -8092, -7640, -7134,
    6574,  5959,  5288,  4561,  3776,  2935,  2037,  1082,
      70,  -998, -2122, -3300, -4533, -5818, -7154, -8540,
   -9975,-11455,-12980,-14548,-16155,-17799,-19478,-21189,
  -22929,-24694,-26482,-28289,-30112,-31947,-33791,-35640,
  -37489,-39336,-41176,-43006,-44821,-46617,-48390,-50137,
  -51853,-53534,-55178,-56778,-58333,-59838,-61289,-62684,
  -64019,-65290,-66494,-67629,-68692,-69679,-70590,-71420,
  -72169,-72835,-73415,-73908,-74313,-74630,-74856,-74992,
   75038
};

// ISO/IEC 11172-3 Table B.7 multi-level prefix LUTs (CC0 packed encoding)
constexpr int16_t kHuffTabs[] = {
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    785,785,785,785,784,784,784,784,513,513,513,513,513,513,513,513,256,256,256,256,256,256,256,256,256,256,256,256,256,256,256,256,
    -255,1313,1298,1282,785,785,785,785,784,784,784,784,769,769,769,769,256,256,256,256,256,256,256,256,256,256,256,256,256,256,256,256,290,288,
    -255,1313,1298,1282,769,769,769,769,529,529,529,529,529,529,529,529,528,528,528,528,528,528,528,528,512,512,512,512,512,512,512,512,290,288,
    -253,-318,-351,-367,785,785,785,785,784,784,784,784,769,769,769,769,256,256,256,256,256,256,256,256,256,256,256,256,256,256,256,256,819,818,547,547,275,275,275,275,561,560,515,546,289,274,288,258,
    -254,-287,1329,1299,1314,1312,1057,1057,1042,1042,1026,1026,784,784,784,784,529,529,529,529,529,529,529,529,769,769,769,769,768,768,768,768,563,560,306,306,291,259,
    -252,-413,-477,-542,1298,-575,1041,1041,784,784,784,784,769,769,769,769,256,256,256,256,256,256,256,256,256,256,256,256,256,256,256,256,-383,-399,1107,1092,1106,1061,849,849,789,789,1104,1091,773,773,1076,1075,341,340,325,309,834,804,577,577,532,532,516,516,832,818,803,816,561,561,531,531,515,546,289,289,288,258,
    -252,-429,-493,-559,1057,1057,1042,1042,529,529,529,529,529,529,529,529,784,784,784,784,769,769,769,769,512,512,512,512,512,512,512,512,-382,1077,-415,1106,1061,1104,849,849,789,789,1091,1076,1029,1075,834,834,597,581,340,340,339,324,804,833,532,532,832,772,818,803,817,787,816,771,290,290,290,290,288,258,
    -253,-349,-414,-447,-463,1329,1299,-479,1314,1312,1057,1057,1042,1042,1026,1026,785,785,785,785,784,784,784,784,769,769,769,769,768,768,768,768,-319,851,821,-335,836,850,805,849,341,340,325,336,533,533,579,579,564,564,773,832,578,548,563,516,321,276,306,291,304,259,
    -251,-572,-733,-830,-863,-879,1041,1041,784,784,784,784,769,769,769,769,256,256,256,256,256,256,256,256,256,256,256,256,256,256,256,256,-511,-527,-543,1396,1351,1381,1366,1395,1335,1380,-559,1334,1138,1138,1063,1063,1350,1392,1031,1031,1062,1062,1364,1363,1120,1120,1333,1348,881,881,881,881,375,374,359,373,343,358,341,325,791,791,1123,1122,-703,1105,1045,-719,865,865,790,790,774,774,1104,1029,338,293,323,308,-799,-815,833,788,772,818,803,816,322,292,307,320,561,531,515,546,289,274,288,258,
    -251,-525,-605,-685,-765,-831,-846,1298,1057,1057,1312,1282,785,785,785,785,784,784,784,784,769,769,769,769,512,512,512,512,512,512,512,512,1399,1398,1383,1367,1382,1396,1351,-511,1381,1366,1139,1139,1079,1079,1124,1124,1364,1349,1363,1333,882,882,882,882,807,807,807,807,1094,1094,1136,1136,373,341,535,535,881,775,867,822,774,-591,324,338,-671,849,550,550,866,864,609,609,293,336,534,534,789,835,773,-751,834,804,308,307,833,788,832,772,562,562,547,547,305,275,560,515,290,290,
    -252,-397,-477,-557,-622,-653,-719,-735,-750,1329,1299,1314,1057,1057,1042,1042,1312,1282,1024,1024,785,785,785,785,784,784,784,784,769,769,769,769,-383,1127,1141,1111,1126,1140,1095,1110,869,869,883,883,1079,1109,882,882,375,374,807,868,838,881,791,-463,867,822,368,263,852,837,836,-543,610,610,550,550,352,336,534,534,865,774,851,821,850,805,593,533,579,564,773,832,578,578,548,548,577,577,307,276,306,291,516,560,259,259,
    -250,-2107,-2507,-2764,-2909,-2974,-3007,-3023,1041,1041,1040,1040,769,769,769,769,256,256,256,256,256,256,256,256,256,256,256,256,256,256,256,256,-767,-1052,-1213,-1277,-1358,-1405,-1469,-1535,-1550,-1582,-1614,-1647,-1662,-1694,-1726,-1759,-1774,-1807,-1822,-1854,-1886,1565,-1919,-1935,-1951,-1967,1731,1730,1580,1717,-1983,1729,1564,-1999,1548,-2015,-2031,1715,1595,-2047,1714,-2063,1610,-2079,1609,-2095,1323,1323,1457,1457,1307,1307,1712,1547,1641,1700,1699,1594,1685,1625,1442,1442,1322,1322,-780,-973,-910,1279,1278,1277,1262,1276,1261,1275,1215,1260,1229,-959,974,974,989,989,-943,735,478,478,495,463,506,414,-1039,1003,958,1017,927,942,987,957,431,476,1272,1167,1228,-1183,1256,-1199,895,895,941,941,1242,1227,1212,1135,1014,1014,490,489,503,487,910,1013,985,925,863,894,970,955,1012,847,-1343,831,755,755,984,909,428,366,754,559,-1391,752,486,457,924,997,698,698,983,893,740,740,908,877,739,739,667,667,953,938,497,287,271,271,683,606,590,712,726,574,302,302,738,736,481,286,526,725,605,711,636,724,696,651,589,681,666,710,364,467,573,695,466,466,301,465,379,379,709,604,665,679,316,316,634,633,436,436,464,269,424,394,452,332,438,363,347,408,393,448,331,422,362,407,392,421,346,406,391,376,375,359,1441,1306,-2367,1290,-2383,1337,-2399,-2415,1426,1321,-2431,1411,1336,-2447,-2463,-2479,1169,1169,1049,1049,1424,1289,1412,1352,1319,-2495,1154,1154,1064,1064,1153,1153,416,390,360,404,403,389,344,374,373,343,358,372,327,357,342,311,356,326,1395,1394,1137,1137,1047,1047,1365,1392,1287,1379,1334,1364,1349,1378,1318,1363,792,792,792,792,1152,1152,1032,1032,1121,1121,1046,1046,1120,1120,1030,1030,-2895,1106,1061,1104,849,849,789,789,1091,1076,1029,1090,1060,1075,833,833,309,324,532,532,832,772,818,803,561,561,531,560,515,546,289,274,288,258,
    -250,-1179,-1579,-1836,-1996,-2124,-2253,-2333,-2413,-2477,-2542,-2574,-2607,-2622,-2655,1314,1313,1298,1312,1282,785,785,785,785,1040,1040,1025,1025,768,768,768,768,-766,-798,-830,-862,-895,-911,-927,-943,-959,-975,-991,-1007,-1023,-1039,-1055,-1070,1724,1647,-1103,-1119,1631,1767,1662,1738,1708,1723,-1135,1780,1615,1779,1599,1677,1646,1778,1583,-1151,1777,1567,1737,1692,1765,1722,1707,1630,1751,1661,1764,1614,1736,1676,1763,1750,1645,1598,1721,1691,1762,1706,1582,1761,1566,-1167,1749,1629,767,766,751,765,494,494,735,764,719,749,734,763,447,447,748,718,477,506,431,491,446,476,461,505,415,430,475,445,504,399,460,489,414,503,383,474,429,459,502,502,746,752,488,398,501,473,413,472,486,271,480,270,-1439,-1455,1357,-1471,-1487,-1503,1341,1325,-1519,1489,1463,1403,1309,-1535,1372,1448,1418,1476,1356,1462,1387,-1551,1475,1340,1447,1402,1386,-1567,1068,1068,1474,1461,455,380,468,440,395,425,410,454,364,467,466,464,453,269,409,448,268,432,1371,1473,1432,1417,1308,1460,1355,1446,1459,1431,1083,1083,1401,1416,1458,1445,1067,1067,1370,1457,1051,1051,1291,1430,1385,1444,1354,1415,1400,1443,1082,1082,1173,1113,1186,1066,1185,1050,-1967,1158,1128,1172,1097,1171,1081,-1983,1157,1112,416,266,375,400,1170,1142,1127,1065,793,793,1169,1033,1156,1096,1141,1111,1155,1080,1126,1140,898,898,808,808,897,897,792,792,1095,1152,1032,1125,1110,1139,1079,1124,882,807,838,881,853,791,-2319,867,368,263,822,852,837,866,806,865,-2399,851,352,262,534,534,821,836,594,594,549,549,593,593,533,533,848,773,579,579,564,578,548,563,276,276,577,576,306,291,516,560,305,305,275,259,
    -251,-892,-2058,-2620,-2828,-2957,-3023,-3039,1041,1041,1040,1040,769,769,769,769,256,256,256,256,256,256,256,256,256,256,256,256,256,256,256,256,-511,-527,-543,-559,1530,-575,-591,1528,1527,1407,1526,1391,1023,1023,1023,1023,1525,1375,1268,1268,1103,1103,1087,1087,1039,1039,1523,-604,815,815,815,815,510,495,509,479,508,463,507,447,431,505,415,399,-734,-782,1262,-815,1259,1244,-831,1258,1228,-847,-863,1196,-879,1253,987,987,748,-767,493,493,462,477,414,414,686,669,478,446,461,445,474,429,487,458,412,471,1266,1264,1009,1009,799,799,-1019,-1276,-1452,-1581,-1677,-1757,-1821,-1886,-1933,-1997,1257,1257,1483,1468,1512,1422,1497,1406,1467,1496,1421,1510,1134,1134,1225,1225,1466,1451,1374,1405,1252,1252,1358,1480,1164,1164,1251,1251,1238,1238,1389,1465,-1407,1054,1101,-1423,1207,-1439,830,830,1248,1038,1237,1117,1223,1148,1236,1208,411,426,395,410,379,269,1193,1222,1132,1235,1221,1116,976,976,1192,1162,1177,1220,1131,1191,963,963,-1647,961,780,-1663,558,558,994,993,437,408,393,407,829,978,813,797,947,-1743,721,721,377,392,844,950,828,890,706,706,812,859,796,960,948,843,934,874,571,571,-1919,690,555,689,421,346,539,539,944,779,918,873,932,842,903,888,570,570,931,917,674,674,-2575,1562,-2591,1609,-2607,1654,1322,1322,1441,1441,1696,1546,1683,1593,1669,1624,1426,1426,1321,1321,1639,1680,1425,1425,1305,1305,1545,1668,1608,1623,1667,1592,1638,1666,1320,1320,1652,1607,1409,1409,1304,1304,1288,1288,1664,1637,1395,1395,1335,1335,1622,1636,1394,1394,1319,1319,1606,1621,1392,1392,1137,1137,1137,1137,345,390,360,375,404,373,1047,-2751,-2767,-2783,1062,1121,1046,-2799,1077,-2815,1106,1061,789,789,1105,1104,263,355,310,340,325,354,352,262,339,324,1091,1076,1029,1090,1060,1075,833,833,788,788,1088,1028,818,818,803,803,561,561,531,531,816,771,546,546,289,274,288,258,
    -253,-317,-381,-446,-478,-509,1279,1279,-811,-1179,-1451,-1756,-1900,-2028,-2189,-2253,-2333,-2414,-2445,-2511,-2526,1313,1298,-2559,1041,1041,1040,1040,1025,1025,1024,1024,1022,1007,1021,991,1020,975,1019,959,687,687,1018,1017,671,671,655,655,1016,1015,639,639,758,758,623,623,757,607,756,591,755,575,754,559,543,543,1009,783,-575,-621,-685,-749,496,-590,750,749,734,748,974,989,1003,958,988,973,1002,942,987,957,972,1001,926,986,941,971,956,1000,910,985,925,999,894,970,-1071,-1087,-1102,1390,-1135,1436,1509,1451,1374,-1151,1405,1358,1480,1420,-1167,1507,1494,1389,1342,1465,1435,1450,1326,1505,1310,1493,1373,1479,1404,1492,1464,1419,428,443,472,397,736,526,464,464,486,457,442,471,484,482,1357,1449,1434,1478,1388,1491,1341,1490,1325,1489,1463,1403,1309,1477,1372,1448,1418,1433,1476,1356,1462,1387,-1439,1475,1340,1447,1402,1474,1324,1461,1371,1473,269,448,1432,1417,1308,1460,-1711,1459,-1727,1441,1099,1099,1446,1386,1431,1401,-1743,1289,1083,1083,1160,1160,1458,1445,1067,1067,1370,1457,1307,1430,1129,1129,1098,1098,268,432,267,416,266,400,-1887,1144,1187,1082,1173,1113,1186,1066,1050,1158,1128,1143,1172,1097,1171,1081,420,391,1157,1112,1170,1142,1127,1065,1169,1049,1156,1096,1141,1111,1155,1080,1126,1154,1064,1153,1140,1095,1048,-2159,1125,1110,1137,-2175,823,823,1139,1138,807,807,384,264,368,263,868,838,853,791,867,822,852,837,866,806,865,790,-2319,851,821,836,352,262,850,805,849,-2399,533,533,835,820,336,261,578,548,563,577,532,532,832,772,562,562,547,547,305,275,560,515,290,290,288,258
};
constexpr uint8_t kCount1A[28] = {
    130,162,193,209,44,28,76,140,9,9,9,9,9,9,9,9,190,254,222,238,126,94,157,157,109,61,173,205
};
constexpr uint8_t kCount1B[16] = {
    252,236,220,204,188,172,156,140,124,108,92,76,60,44,28,12
};
constexpr int16_t kHuffTabIndex[32] = {
    0,32,64,98,0,132,180,218,292,364,426,538,648,746,0,1126,
    1460,1460,1460,1460,1460,1460,1460,1460,
    1842,1842,1842,1842,1842,1842,1842,1842
};
constexpr uint8_t kHuffLinbits[32] = {
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    1,2,3,4,6,8,10,13,4,5,6,7,8,9,11,13
};

// Bitrate (kbps) for MPEG-1 Layer III and MPEG-2/2.5 Layer III
constexpr uint16_t kBitrates[2][16] = {
    {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0},
    {0,  8, 16, 24, 32, 40, 48, 56,  64,  80,  96, 112, 128, 144, 160, 0},
};
constexpr uint32_t kSampleRates[9] = {
    44100, 48000, 32000, 22050, 24000, 16000, 11025, 12000, 8000
};

// ISO/IEC 11172-3 Table B.8 & ISO/IEC 13818-3 Table B.1 scalefactor band widths
constexpr uint8_t kSfbLong[9][23] = {
    {4,4,4,4,4,4,6,6,8,8,10,12,16,20,24,28,34,42,50,54,76,158,0},      // 44100
    {4,4,4,4,4,4,6,6,6,8,10,12,16,18,22,28,34,40,46,54,54,192,0},      // 48000
    {4,4,4,4,4,4,6,6,8,10,12,16,20,24,30,38,46,56,68,84,102,26,0},     // 32000
    {6,6,6,6,6,6,8,10,12,14,16,20,24,28,32,38,46,52,60,68,58,54,0},    // 22050
    {6,6,6,6,6,6,8,10,12,14,16,18,22,26,32,38,46,54,62,70,76,36,0},    // 24000
    {6,6,6,6,6,6,8,10,12,14,16,20,24,28,32,38,46,52,60,68,58,54,0},    // 16000
    {6,6,6,6,6,6,8,10,12,14,16,20,24,28,32,38,46,52,60,68,58,54,0},    // 11025
    {6,6,6,6,6,6,8,10,12,14,16,20,24,28,32,38,46,52,60,68,58,54,0},    // 12000
    {12,12,12,12,12,12,16,20,24,28,32,40,48,56,64,76,90,2,2,2,2,2,0},  // 8000
};
constexpr uint8_t kSfbShort[9][13] = {
    {4,4,4,4,6,8,10,12,14,18,22,30,56},   // 44100
    {4,4,4,4,6,6,10,12,14,16,20,26,66},   // 48000
    {4,4,4,4,6,8,12,16,20,26,34,42,12},   // 32000
    {4,4,4,6,6,8,10,14,18,26,32,42,18},   // 22050
    {4,4,4,6,8,10,12,14,18,24,32,44,12},  // 24000
    {4,4,4,6,8,10,12,14,18,24,30,40,18},  // 16000
    {4,4,4,6,8,10,12,14,18,24,30,40,18},  // 11025
    {4,4,4,6,8,10,12,14,18,24,30,40,18},  // 12000
    {8,8,8,12,16,20,24,28,36,2,2,2,26},   // 8000
};
constexpr uint8_t kSlen1[16] = {0,0,0,0,3,1,1,1,2,2,2,3,3,3,4,4};
constexpr uint8_t kSlen2[16] = {0,1,2,3,0,1,2,3,1,2,3,1,2,3,2,3};
constexpr uint8_t kPretab[22] = {0,0,0,0,0,0,0,0,0,0,0,1,1,1,1,2,2,3,3,3,2,0};
constexpr uint8_t kLsfNrSfb[6][3][4] = {
    {{6,5,5,5}, {9,9,9,9}, {6,9,9,9}},
    {{6,5,7,3}, {9,9,12,6}, {6,9,12,6}},
    {{11,10,0,0}, {18,18,0,0}, {15,18,0,0}},
    {{7,7,7,0}, {12,12,12,0}, {6,15,12,0}},
    {{6,6,6,3}, {12,9,9,6}, {6,12,9,6}},
    {{8,8,5,0}, {15,12,9,0}, {6,18,9,0}},
};

struct FrameHeader {
    bool     lsf = false;
    bool     mpeg25 = false;
    bool     has_crc = false;
    uint32_t bitrate_bps = 0;
    uint32_t sample_rate = 0;
    uint8_t  sr_idx = 0;       // 0..8
    uint8_t  padding = 0;
    uint8_t  mode = 0;         // 0=stereo, 1=joint, 2=dual, 3=mono
    uint8_t  mode_ext = 0;
    uint8_t  channels = 0;
    bool     ms_stereo = false;
    bool     intensity_stereo = false;
    size_t   frame_bytes = 0;
    size_t   side_info_bytes = 0;
    size_t   header_and_side = 0;
};

inline bool parse_header(const uint8_t* h, FrameHeader& out) {
    if (h[0] != 0xFFu || (h[1] & 0xE0u) != 0xE0u) return false;
    const uint8_t ver_bits = static_cast<uint8_t>((h[1] >> 3) & 3u);
    const uint8_t layer_bits = static_cast<uint8_t>((h[1] >> 1) & 3u);
    if (ver_bits == 1u || layer_bits != 1u) return false; // Layer III only
    const uint8_t br_idx = static_cast<uint8_t>((h[2] >> 4) & 0x0Fu);
    const uint8_t sr_sub = static_cast<uint8_t>((h[2] >> 2) & 3u);
    if (br_idx == 0u || br_idx == 15u || sr_sub == 3u) return false;

    const bool lsf = (ver_bits != 3u);
    const bool mpeg25 = (ver_bits == 0u);
    const uint8_t sr_idx = static_cast<uint8_t>((mpeg25 ? 6u : (lsf ? 3u : 0u)) + sr_sub);
    const uint32_t sr = kSampleRates[sr_idx];
    const uint32_t br = static_cast<uint32_t>(kBitrates[lsf ? 1 : 0][br_idx]) * 1000u;
    const uint8_t pad = static_cast<uint8_t>((h[2] >> 1) & 1u);
    const uint8_t mode = static_cast<uint8_t>((h[3] >> 6) & 3u);
    const uint8_t mode_ext = static_cast<uint8_t>((h[3] >> 4) & 3u);
    const uint8_t ch = (mode == 3u) ? 1u : 2u;
    const bool has_crc = ((h[1] & 1u) == 0u);

    const size_t side_bytes = lsf ? (ch == 1u ? 9u : 17u) : (ch == 1u ? 17u : 32u);
    const size_t hdr_side = 4u + (has_crc ? 2u : 0u) + side_bytes;
    const size_t fbytes = static_cast<size_t>((lsf ? 72u : 144u) * br / sr + pad);
    if (fbytes < hdr_side || fbytes > 2880u) return false;

    out.lsf = lsf;
    out.mpeg25 = mpeg25;
    out.has_crc = has_crc;
    out.bitrate_bps = br;
    out.sample_rate = sr;
    out.sr_idx = sr_idx;
    out.padding = pad;
    out.mode = mode;
    out.mode_ext = mode_ext;
    out.channels = ch;
    out.ms_stereo = (mode == 1u) && ((mode_ext & 2u) != 0u);
    out.intensity_stereo = (mode == 1u) && ((mode_ext & 1u) != 0u);
    out.frame_bytes = fbytes;
    out.side_info_bytes = side_bytes;
    out.header_and_side = hdr_side;
    return true;
}

class BitReader {
public:
    BitReader(const uint8_t* data, size_t bytes)
        : data_(data), bytes_(bytes), total_bits_(bytes * 8u), pos_(0) {}

    size_t pos() const { return pos_; }
    size_t total_bits() const { return total_bits_; }
    void set_pos(size_t p) { pos_ = std::min(p, total_bits_); }

    uint32_t peek(unsigned n) const {
        if (n == 0u || n > 24u) return 0u;
        const size_t bi = pos_ >> 3;
        const unsigned bo = static_cast<unsigned>(pos_ & 7u);
        uint32_t w = 0u;
        for (size_t i = 0; i < 4u; ++i) {
            w = (w << 8) | ((bi + i < bytes_) ? static_cast<uint32_t>(data_[bi + i]) : 0u);
        }
        w <<= bo;
        return w >> (32u - n);
    }

    uint32_t read(unsigned n) {
        const uint32_t v = peek(n);
        pos_ += n;
        return v;
    }

    void skip(size_t n) { pos_ += n; }

private:
    const uint8_t* data_;
    size_t         bytes_;
    size_t         total_bits_;
    size_t         pos_;
};

class Mp3StreamDecoder {
public:
    Mp3StreamDecoder() {
        // Precompute ISO/IEC 11172-3 antialias, IMDCT windows/matrices, and polyphase filterbank tables.
        static constexpr float kCi[8] = {
            -0.6f, -0.535f, -0.33f, -0.185f, -0.095f, -0.041f, -0.0142f, -0.0037f
        };
        for (int i = 0; i < 8; ++i) {
            const float sq = std::sqrt(1.0f + kCi[i] * kCi[i]);
            cs_[i] = 1.0f / sq;
            ca_[i] = kCi[i] / sq;
        }

        // IMDCT 36-point windows: 0=normal, 1=start, 3=stop; and 12-point short window
        for (int i = 0; i < 36; ++i) {
            win36_[0][i] = std::sin((kPi / 36.0f) * (static_cast<float>(i) + 0.5f));
        }
        for (int i = 0; i < 18; ++i) win36_[1][i] = win36_[0][i];
        for (int i = 18; i < 24; ++i) win36_[1][i] = 1.0f;
        for (int i = 24; i < 30; ++i) win36_[1][i] = std::sin((kPi / 12.0f) * (static_cast<float>(i - 18) + 0.5f));
        for (int i = 30; i < 36; ++i) win36_[1][i] = 0.0f;

        for (int i = 0; i < 6; ++i) win36_[3][i] = 0.0f;
        for (int i = 6; i < 12; ++i) win36_[3][i] = std::sin((kPi / 12.0f) * (static_cast<float>(i - 6) + 0.5f));
        for (int i = 12; i < 18; ++i) win36_[3][i] = 1.0f;
        for (int i = 18; i < 36; ++i) win36_[3][i] = win36_[0][i];

        for (int i = 0; i < 12; ++i) {
            win12_[i] = std::sin((kPi / 12.0f) * (static_cast<float>(i) + 0.5f));
        }

        for (int i = 0; i < 36; ++i) {
            for (int k = 0; k < 18; ++k) {
                cos36_[i][k] = std::cos((kPi / 72.0f) * static_cast<float>((2 * i + 19) * (2 * k + 1)));
            }
        }
        for (int i = 0; i < 12; ++i) {
            for (int k = 0; k < 6; ++k) {
                cos12_[i][k] = std::cos((kPi / 24.0f) * static_cast<float>((2 * i + 7) * (2 * k + 1)));
            }
        }

        // Polyphase synthesis 64x32 DCT matrix: cos((16 + i) * (2*k + 1) * pi / 64)
        for (int i = 0; i < 64; ++i) {
            for (int k = 0; k < 32; ++k) {
                syn_cos_[i][k] = std::cos(static_cast<float>((16 + i) * (2 * k + 1)) * (kPi / 64.0f));
            }
        }

        // Expand ISO/IEC 11172-3 Table B.3 synthesis window D[512] from symmetric 257-tap enwindow
        float c_proto[512]{};
        for (int i = 0; i <= 256; ++i) {
            const float v = static_cast<float>(kEnwindow[i]) / 65536.0f;
            c_proto[i] = ((i & 64) != 0) ? -v : v;
        }
        for (int i = 1; i < 256; ++i) {
            c_proto[512 - i] = c_proto[i];
        }
        for (int i = 0; i < 512; ++i) {
            syn_d_[i] = ((i & 64) != 0) ? -c_proto[i] : c_proto[i];
        }

        // Small power table |is|^(4/3) for 0..64 (larger values use val * cbrt(val))
        for (int i = 0; i < 65; ++i) {
            const float f = static_cast<float>(i);
            pow43_[i] = f * std::cbrt(f);
        }
        reset();
    }

    void reset() {
        reservoir_.clear();
        std::memset(overlap_, 0, sizeof(overlap_));
        std::memset(v_buf_, 0, sizeof(v_buf_));
        v_off_[0] = v_off_[1] = 0;
        frames_decoded_ = 0;
    }

    bool decode_frame(const uint8_t* frame, size_t frame_bytes, const FrameHeader& hdr, media::AudioFrame& out) {
        out.samples.clear();
        out.frames = 0;
        out.sample_rate = hdr.sample_rate;
        out.channels = hdr.channels;
        out.pts_us = media::kNoPts;

        if (!frame || frame_bytes < hdr.header_and_side) return false;

        // Skip Xing / Info / VBRI metadata header frames cleanly on stream start
        if (frames_decoded_ == 0) {
            const size_t xoff = hdr.header_and_side;
            if (xoff + 4u <= frame_bytes &&
                (std::memcmp(frame + xoff, "Xing", 4) == 0 || std::memcmp(frame + xoff, "Info", 4) == 0)) {
                return false;
            }
            if (frame_bytes >= 40u && std::memcmp(frame + 36u, "VBRI", 4) == 0) {
                return false;
            }
        }

        const uint8_t* side = frame + 4u + (hdr.has_crc ? 2u : 0u);
        BitReader sbr(side, hdr.side_info_bytes);

        const uint32_t main_data_begin = sbr.read(hdr.lsf ? 8u : 9u);
        if (hdr.lsf) {
            sbr.skip(hdr.channels == 1u ? 1u : 2u);
        } else {
            sbr.skip(hdr.channels == 1u ? 5u : 3u);
        }

        uint8_t scfsi[2][4]{};
        if (!hdr.lsf) {
            for (uint8_t ch = 0; ch < hdr.channels; ++ch) {
                for (int b = 0; b < 4; ++b) scfsi[ch][b] = static_cast<uint8_t>(sbr.read(1u));
            }
        }

        struct GrInfo {
            uint16_t part2_3_length = 0;
            uint16_t big_values = 0;
            uint8_t  global_gain = 0;
            uint16_t scalefac_compress = 0;
            uint8_t  window_switching = 0;
            uint8_t  block_type = 0;
            uint8_t  mixed_block = 0;
            uint8_t  table_select[3]{};
            uint8_t  subblock_gain[3]{};
            uint8_t  region_count[3]{};
            uint8_t  preflag = 0;
            uint8_t  scalefac_scale = 0;
            uint8_t  count1_table = 0;
            uint8_t  n_long_sfb = 22;
            uint8_t  n_short_sfb = 0;
            uint8_t  sfb_widths[42]{};
            uint8_t  sfb_count = 0;
        };

        const uint8_t n_granules = hdr.lsf ? 1u : 2u;
        GrInfo gr_info[2][2]{};

        for (uint8_t gr = 0; gr < n_granules; ++gr) {
            for (uint8_t ch = 0; ch < hdr.channels; ++ch) {
                GrInfo& g = gr_info[gr][ch];
                g.part2_3_length = static_cast<uint16_t>(sbr.read(12u));
                g.big_values = static_cast<uint16_t>(std::min<uint32_t>(sbr.read(9u), 288u));
                g.global_gain = static_cast<uint8_t>(sbr.read(8u));
                g.scalefac_compress = static_cast<uint16_t>(sbr.read(hdr.lsf ? 9u : 4u));
                g.window_switching = static_cast<uint8_t>(sbr.read(1u));
                if (g.window_switching) {
                    g.block_type = static_cast<uint8_t>(sbr.read(2u));
                    if (g.block_type == 0u) return false; // reserved invalid block_type
                    g.mixed_block = static_cast<uint8_t>(sbr.read(1u));
                    g.table_select[0] = static_cast<uint8_t>(sbr.read(5u));
                    g.table_select[1] = static_cast<uint8_t>(sbr.read(5u));
                    g.table_select[2] = 0u;
                    g.subblock_gain[0] = static_cast<uint8_t>(sbr.read(3u));
                    g.subblock_gain[1] = static_cast<uint8_t>(sbr.read(3u));
                    g.subblock_gain[2] = static_cast<uint8_t>(sbr.read(3u));
                    g.region_count[0] = (g.block_type == 2u && !g.mixed_block) ? 8u : 7u;
                    g.region_count[1] = 255u;
                    g.region_count[2] = 0u;
                } else {
                    g.block_type = 0u;
                    g.mixed_block = 0u;
                    g.table_select[0] = static_cast<uint8_t>(sbr.read(5u));
                    g.table_select[1] = static_cast<uint8_t>(sbr.read(5u));
                    g.table_select[2] = static_cast<uint8_t>(sbr.read(5u));
                    g.region_count[0] = static_cast<uint8_t>(sbr.read(4u));
                    g.region_count[1] = static_cast<uint8_t>(sbr.read(3u));
                    g.region_count[2] = 255u;
                }
                g.preflag = hdr.lsf ? static_cast<uint8_t>(g.scalefac_compress >= 500u ? 1u : 0u)
                                    : static_cast<uint8_t>(sbr.read(1u));
                g.scalefac_scale = static_cast<uint8_t>(sbr.read(1u));
                g.count1_table = static_cast<uint8_t>(sbr.read(1u));

                // Build unified SFB width table for Huffman & scalefactor stepping
                if (g.block_type == 2u && !g.mixed_block) {
                    g.n_long_sfb = 0;
                    g.n_short_sfb = 39;
                    g.sfb_count = 39;
                    for (int b = 0; b < 13; ++b) {
                        const uint8_t w = kSfbShort[hdr.sr_idx][b];
                        g.sfb_widths[b * 3 + 0] = w;
                        g.sfb_widths[b * 3 + 1] = w;
                        g.sfb_widths[b * 3 + 2] = w;
                    }
                } else if (g.block_type == 2u && g.mixed_block) {
                    const uint8_t nl = hdr.lsf ? (hdr.sr_idx == 8u ? 3u : 6u) : 8u;
                    g.n_long_sfb = nl;
                    g.n_short_sfb = 30;
                    g.sfb_count = static_cast<uint8_t>(nl + 30u);
                    for (uint8_t b = 0; b < nl; ++b) g.sfb_widths[b] = kSfbLong[hdr.sr_idx][b];
                    for (int b = 3; b < 13; ++b) {
                        const uint8_t w = kSfbShort[hdr.sr_idx][b];
                        g.sfb_widths[nl + (b - 3) * 3 + 0] = w;
                        g.sfb_widths[nl + (b - 3) * 3 + 1] = w;
                        g.sfb_widths[nl + (b - 3) * 3 + 2] = w;
                    }
                } else {
                    g.n_long_sfb = 22;
                    g.n_short_sfb = 0;
                    g.sfb_count = 22;
                    for (int b = 0; b < 22; ++b) g.sfb_widths[b] = kSfbLong[hdr.sr_idx][b];
                }
                g.sfb_widths[g.sfb_count] = 0;
            }
        }

        // Bit reservoir assembly (bounded strictly to <= 512 + 2880 bytes)
        const uint8_t* frame_main = frame + hdr.header_and_side;
        const size_t frame_main_len = frame_bytes - hdr.header_and_side;
        if (main_data_begin > reservoir_.size()) {
            // Mid-stream tune-in: prime reservoir and wait for next frame
            reservoir_.insert(reservoir_.end(), frame_main, frame_main + frame_main_len);
            if (reservoir_.size() > 512u) {
                reservoir_.erase(reservoir_.begin(),
                                 reservoir_.begin() + static_cast<std::ptrdiff_t>(reservoir_.size() - 512u));
            }
            return false;
        }

        main_buf_.clear();
        main_buf_.reserve(main_data_begin + frame_main_len + 8u);
        if (main_data_begin > 0u) {
            const size_t off = reservoir_.size() - main_data_begin;
            main_buf_.insert(main_buf_.end(), reservoir_.begin() + static_cast<std::ptrdiff_t>(off), reservoir_.end());
        }
        main_buf_.insert(main_buf_.end(), frame_main, frame_main + frame_main_len);

        // Save trailing <= 512 bytes for next frame's bit reservoir
        const size_t keep = std::min<size_t>(main_buf_.size(), 512u);
        reservoir_.assign(main_buf_.end() - static_cast<std::ptrdiff_t>(keep), main_buf_.end());

        BitReader mbr(main_buf_.data(), main_buf_.size());
        const size_t samples_per_frame = hdr.lsf ? 576u : 1152u;
        out.samples.resize(samples_per_frame * hdr.channels, 0.0f);
        out.frames = static_cast<uint32_t>(samples_per_frame);

        uint8_t prev_scf_l[2][22]{};
        float xr[2][576]{};
        float reordered[576]{};
        float sb_out[32][18]{};

        for (uint8_t gr = 0; gr < n_granules; ++gr) {
            int rzero[2] = {0, 0};
            uint8_t is_pos[40]{};
            uint8_t is_max[40]{};
            std::memset(is_pos, 7, sizeof(is_pos));
            std::memset(is_max, 7, sizeof(is_max));
            uint8_t lsf_intensity_scale = 0;

            for (uint8_t ch = 0; ch < hdr.channels; ++ch) {
                const GrInfo& g = gr_info[gr][ch];
                const size_t gr_start = mbr.pos();
                const size_t gr_end = std::min(mbr.total_bits(), gr_start + static_cast<size_t>(g.part2_3_length));

                uint8_t scf_raw[40]{};
                if (!hdr.lsf) {
                    const uint8_t s1 = kSlen1[g.scalefac_compress & 15u];
                    const uint8_t s2 = kSlen2[g.scalefac_compress & 15u];
                    if (g.block_type == 2u && g.mixed_block) {
                        for (int b = 0; b < 8; ++b) scf_raw[b] = static_cast<uint8_t>(s1 ? mbr.read(s1) : 0u);
                        for (int b = 3; b < 6; ++b) {
                            for (int w = 0; w < 3; ++w)
                                scf_raw[8 + (b - 3) * 3 + w] = static_cast<uint8_t>(s1 ? mbr.read(s1) : 0u);
                        }
                        for (int b = 6; b < 12; ++b) {
                            for (int w = 0; w < 3; ++w)
                                scf_raw[8 + (b - 3) * 3 + w] = static_cast<uint8_t>(s2 ? mbr.read(s2) : 0u);
                        }
                    } else if (g.block_type == 2u) {
                        for (int b = 0; b < 6; ++b) {
                            for (int w = 0; w < 3; ++w)
                                scf_raw[b * 3 + w] = static_cast<uint8_t>(s1 ? mbr.read(s1) : 0u);
                        }
                        for (int b = 6; b < 12; ++b) {
                            for (int w = 0; w < 3; ++w)
                                scf_raw[b * 3 + w] = static_cast<uint8_t>(s2 ? mbr.read(s2) : 0u);
                        }
                    } else {
                        static constexpr int kGrpEnd[4] = {6, 11, 16, 21};
                        int b = 0;
                        for (int grp = 0; grp < 4; ++grp) {
                            const uint8_t sl = (grp < 2) ? s1 : s2;
                            const bool reuse = (gr == 1u && scfsi[ch][grp] != 0u);
                            for (; b < kGrpEnd[grp]; ++b) {
                                if (reuse) {
                                    scf_raw[b] = prev_scf_l[ch][b];
                                } else {
                                    scf_raw[b] = static_cast<uint8_t>(sl ? mbr.read(sl) : 0u);
                                    prev_scf_l[ch][b] = scf_raw[b];
                                }
                            }
                        }
                    }
                    if (ch == 1u && hdr.intensity_stereo) {
                        for (int i = 0; i < 40; ++i) { is_pos[i] = scf_raw[i]; is_max[i] = 7u; }
                    }
                } else {
                    // MPEG-2 / MPEG-2.5 (LSF) 9-bit scalefac_compress
                    uint32_t sfc = g.scalefac_compress;
                    uint8_t slen[4]{};
                    int blk_num = 0;
                    const bool is_ch1 = (ch == 1u && hdr.intensity_stereo);
                    if (!is_ch1) {
                        if (sfc < 400u) {
                            slen[0] = static_cast<uint8_t>((sfc >> 4) / 5u);
                            slen[1] = static_cast<uint8_t>((sfc >> 4) % 5u);
                            slen[2] = static_cast<uint8_t>((sfc & 15u) >> 2);
                            slen[3] = static_cast<uint8_t>(sfc & 3u);
                            blk_num = 0;
                        } else if (sfc < 500u) {
                            sfc -= 400u;
                            slen[0] = static_cast<uint8_t>((sfc >> 2) / 5u);
                            slen[1] = static_cast<uint8_t>((sfc >> 2) % 5u);
                            slen[2] = static_cast<uint8_t>(sfc & 3u);
                            blk_num = 1;
                        } else {
                            sfc -= 500u;
                            slen[0] = static_cast<uint8_t>(sfc / 3u);
                            slen[1] = static_cast<uint8_t>(sfc % 3u);
                            blk_num = 2;
                        }
                    } else {
                        lsf_intensity_scale = static_cast<uint8_t>(sfc & 1u);
                        sfc >>= 1;
                        if (sfc < 180u) {
                            slen[0] = static_cast<uint8_t>(sfc / 36u);
                            slen[1] = static_cast<uint8_t>((sfc % 36u) / 6u);
                            slen[2] = static_cast<uint8_t>((sfc % 36u) % 6u);
                            blk_num = 3;
                        } else if (sfc < 244u) {
                            sfc -= 180u;
                            slen[0] = static_cast<uint8_t>((sfc & 63u) >> 4);
                            slen[1] = static_cast<uint8_t>((sfc & 15u) >> 2);
                            slen[2] = static_cast<uint8_t>(sfc & 3u);
                            blk_num = 4;
                        } else {
                            sfc -= 244u;
                            slen[0] = static_cast<uint8_t>(sfc / 3u);
                            slen[1] = static_cast<uint8_t>(sfc % 3u);
                            blk_num = 5;
                        }
                    }
                    const int bt_idx = (g.block_type == 2u) ? (g.mixed_block ? 2 : 1) : 0;
                    int idx = 0;
                    for (int p = 0; p < 4; ++p) {
                        const uint8_t cnt = kLsfNrSfb[blk_num][bt_idx][p];
                        const uint8_t bits = slen[p];
                        const uint8_t mx = static_cast<uint8_t>((1u << bits) - 1u);
                        for (uint8_t k = 0; k < cnt && idx < 39; ++k, ++idx) {
                            const uint8_t v = static_cast<uint8_t>(bits ? mbr.read(bits) : 0u);
                            scf_raw[idx] = v;
                            if (is_ch1) { is_pos[idx] = v; is_max[idx] = mx; }
                        }
                    }
                }

                // Compute linear dequantization gain per scalefactor band entry
                float scf_gain[42]{};
                const float sf_mult = g.scalefac_scale ? -1.0f : -0.5f;
                const float gbase = 0.25f * static_cast<float>(static_cast<int>(g.global_gain) - 210);
                for (uint8_t i = 0; i < g.sfb_count; ++i) {
                    float expo = gbase;
                    if (i < g.n_long_sfb) {
                        const int sf = static_cast<int>(scf_raw[i]) +
                                       (g.preflag ? static_cast<int>(kPretab[std::min<uint8_t>(i, 21u)]) : 0);
                        expo += sf_mult * static_cast<float>(sf);
                    } else {
                        const uint8_t si = static_cast<uint8_t>(i - g.n_long_sfb);
                        const uint8_t w = static_cast<uint8_t>(si % 3u);
                        expo += -2.0f * static_cast<float>(g.subblock_gain[w]) +
                                sf_mult * static_cast<float>(scf_raw[i]);
                    }
                    scf_gain[i] = std::pow(2.0f, expo);
                }

                // Decode Huffman big_values + count1 and requantize directly into xr[ch]
                std::memset(xr[ch], 0, sizeof(xr[ch]));
                int pos_line = 0;
                int sfb_i = 0;
                int sfb_rem = g.sfb_widths[0];
                float cur_gain = scf_gain[0];

                auto advance_sfb = [&]() {
                    while (sfb_rem <= 0 && sfb_i + 1 < static_cast<int>(g.sfb_count)) {
                        ++sfb_i;
                        sfb_rem = g.sfb_widths[sfb_i];
                        cur_gain = scf_gain[sfb_i];
                    }
                };
                auto deq_val = [&](uint32_t mag) -> float {
                    if (mag == 0u) return 0.0f;
                    const float p = (mag <= 64u) ? pow43_[mag]
                                                 : (static_cast<float>(mag) * std::cbrt(static_cast<float>(mag)));
                    const uint32_t sign = mbr.read(1u);
                    return sign ? (-p * cur_gain) : (p * cur_gain);
                };

                // Compute sample-index boundaries for regions 0, 1, 2
                const int big_end = static_cast<int>(g.big_values) * 2;
                int reg_end[3] = {big_end, big_end, big_end};
                {
                    int acc = 0;
                    int b = 0;
                    const int r0_bands = static_cast<int>(g.region_count[0]) + 1;
                    for (int k = 0; k < r0_bands && b < static_cast<int>(g.sfb_count); ++k, ++b) acc += g.sfb_widths[b];
                    reg_end[0] = std::min(acc, big_end);
                    const int r1_bands = static_cast<int>(g.region_count[1]) + 1;
                    for (int k = 0; k < r1_bands && b < static_cast<int>(g.sfb_count); ++k, ++b) acc += g.sfb_widths[b];
                    reg_end[1] = std::min(acc, big_end);
                    reg_end[2] = big_end;
                }

                for (int reg = 0; reg < 3 && pos_line < big_end; ++reg) {
                    const int end_r = reg_end[reg];
                    const uint8_t tab_num = g.table_select[reg] & 31u;
                    const int16_t* codebook = kHuffTabs + kHuffTabIndex[tab_num];
                    const uint8_t linbits = kHuffLinbits[tab_num];
                    while (pos_line + 1 < end_r && mbr.pos() < gr_end) {
                        advance_sfb();
                        if (tab_num == 0u) {
                            pos_line += 2;
                            sfb_rem -= 2;
                            continue;
                        }
                        int w = 5;
                        int leaf = codebook[mbr.peek(static_cast<unsigned>(w))];
                        while (leaf < 0) {
                            mbr.skip(static_cast<size_t>(w));
                            w = leaf & 7;
                            leaf = codebook[static_cast<int>(mbr.peek(static_cast<unsigned>(w))) - (leaf >> 3)];
                        }
                        mbr.skip(static_cast<size_t>(leaf >> 8));
                        if (mbr.pos() > gr_end) break;

                        uint32_t x = static_cast<uint32_t>(leaf & 0x0F);
                        uint32_t y = static_cast<uint32_t>((leaf >> 4) & 0x0F);
                        if (x == 15u && linbits > 0u) x += mbr.read(linbits);
                        xr[ch][pos_line] = deq_val(x);
                        if (y == 15u && linbits > 0u) y += mbr.read(linbits);
                        xr[ch][pos_line + 1] = deq_val(y);
                        pos_line += 2;
                        sfb_rem -= 2;
                    }
                }

                // Count1 region (quadruples of {-1, 0, +1})
                const uint8_t* c1_tab = g.count1_table ? kCount1B : kCount1A;
                while (pos_line + 3 < 576 && mbr.pos() < gr_end) {
                    int leaf = c1_tab[mbr.peek(4u)];
                    if ((leaf & 8) == 0) {
                        const unsigned sub_w = static_cast<unsigned>(leaf & 3);
                        const uint32_t extra = (mbr.peek(4u + sub_w) & ((1u << sub_w) - 1u));
                        leaf = c1_tab[(leaf >> 3) + static_cast<int>(extra)];
                    }
                    const size_t bits_used = static_cast<size_t>(leaf & 7);
                    if (mbr.pos() + bits_used > gr_end) break;
                    mbr.skip(bits_used);

                    for (int s = 0; s < 4; ++s) {
                        if (s == 0 || s == 2) advance_sfb();
                        if (leaf & (128 >> s)) {
                            if (mbr.pos() < gr_end) {
                                const uint32_t sign = mbr.read(1u);
                                xr[ch][pos_line + s] = sign ? -cur_gain : cur_gain;
                            }
                        }
                        --sfb_rem;
                    }
                    pos_line += 4;
                }
                rzero[ch] = std::min(pos_line, 576);
                mbr.set_pos(gr_end);
            }

            // Joint Stereo processing (M/S and/or Intensity Stereo)
            if (hdr.channels == 2u && hdr.mode == 1u) {
                const GrInfo& g0 = gr_info[gr][0];
                const int rz1 = rzero[1];
                int ms_end = std::max(rzero[0], rzero[1]);
                if (hdr.intensity_stereo) {
                    // Apply intensity stereo on scalefactor bands at/above rzero[1]
                    ms_end = rz1;
                    int pos = 0;
                    for (uint8_t b = 0; b < g0.sfb_count && pos < 576; ++b) {
                        const int w = g0.sfb_widths[b];
                        const int bend = std::min(576, pos + w);
                        if (pos >= rz1) {
                            const uint8_t ip = is_pos[b];
                            const uint8_t im = is_max[b];
                            if (ip < im) {
                                float kl = 1.0f, kr = 1.0f;
                                if (!hdr.lsf) {
                                    const float t = std::tan(static_cast<float>(ip) * (kPi / 12.0f));
                                    kl = t / (1.0f + t);
                                    kr = 1.0f / (1.0f + t);
                                } else {
                                    const float k = std::pow(
                                        2.0f,
                                        (lsf_intensity_scale ? -0.5f : -0.25f) * static_cast<float>((ip + 1u) >> 1));
                                    if (ip == 0u) { kl = 1.0f; kr = 1.0f; }
                                    else if (ip & 1u) { kl = k; kr = 1.0f; }
                                    else { kl = 1.0f; kr = k; }
                                }
                                for (int i = pos; i < bend; ++i) {
                                    const float v = xr[0][i];
                                    xr[0][i] = v * kl;
                                    xr[1][i] = v * kr;
                                }
                            } else if (hdr.ms_stereo) {
                                for (int i = pos; i < bend; ++i) {
                                    const float m = xr[0][i];
                                    const float s = xr[1][i];
                                    xr[0][i] = (m + s) * kInvSqrt2;
                                    xr[1][i] = (m - s) * kInvSqrt2;
                                }
                            }
                        }
                        pos = bend;
                    }
                }
                if (hdr.ms_stereo) {
                    const int lim = std::min(ms_end, 576);
                    for (int i = 0; i < lim; ++i) {
                        const float m = xr[0][i];
                        const float s = xr[1][i];
                        xr[0][i] = (m + s) * kInvSqrt2;
                        xr[1][i] = (m - s) * kInvSqrt2;
                    }
                }
            }

            // Per-channel reorder -> antialias -> hybrid IMDCT -> polyphase synthesis filterbank
            for (uint8_t ch = 0; ch < hdr.channels; ++ch) {
                const GrInfo& g = gr_info[gr][ch];
                float* spec = xr[ch];

                // 1. Short-block reordering into 32 subbands x (3 windows x 6 lines)
                if (g.block_type == 2u) {
                    std::memset(reordered, 0, sizeof(reordered));
                    int src_i = 0;
                    int dst_wbase = 0;
                    if (g.mixed_block) {
                        std::memcpy(reordered, spec, 36u * sizeof(float));
                        src_i = 36;
                        dst_wbase = 12; // starts at subband 2 (12 short bins per window)
                    }
                    const int first_short = g.mixed_block ? 3 : 0;
                    for (int b = first_short; b < 13 && src_i < 576; ++b) {
                        const int bw = kSfbShort[hdr.sr_idx][b];
                        for (int w = 0; w < 3; ++w) {
                            for (int j = 0; j < bw && src_i < 576; ++j) {
                                const int k = dst_wbase + j;
                                const int sb = k / 6;
                                const int idx = k % 6;
                                if (sb < 32) reordered[sb * 18 + w * 6 + idx] = spec[src_i];
                                ++src_i;
                            }
                        }
                        dst_wbase += bw;
                    }
                    spec = reordered;
                }

                // 2. Antialiasing butterflies
                if (!(g.block_type == 2u && !g.mixed_block)) {
                    const int sb_lim = (g.block_type == 2u && g.mixed_block) ? 1 : 31;
                    for (int sb = 0; sb < sb_lim; ++sb) {
                        for (int i = 0; i < 8; ++i) {
                            const int li = sb * 18 + 17 - i;
                            const int ri = (sb + 1) * 18 + i;
                            const float a = spec[li];
                            const float b = spec[ri];
                            spec[li] = a * cs_[i] - b * ca_[i];
                            spec[ri] = b * cs_[i] + a * ca_[i];
                        }
                    }
                }

                // 3. Hybrid IMDCT + overlap-add + odd-subband odd-sample frequency inversion
                for (int sb = 0; sb < 32; ++sb) {
                    const uint8_t eff_bt = (g.mixed_block && sb < 2) ? 0u : g.block_type;
                    const float* in_sb = spec + sb * 18;
                    float raw[36]{};
                    if (eff_bt == 2u) {
                        for (int w = 0; w < 3; ++w) {
                            const float* xw = in_sb + w * 6;
                            for (int i = 0; i < 12; ++i) {
                                float sum = 0.0f;
                                for (int k = 0; k < 6; ++k) sum += xw[k] * cos12_[i][k];
                                raw[6 + w * 6 + i] += sum * win12_[i];
                            }
                        }
                    } else {
                        const float* win = win36_[eff_bt];
                        for (int i = 0; i < 36; ++i) {
                            float sum = 0.0f;
                            for (int k = 0; k < 18; ++k) sum += in_sb[k] * cos36_[i][k];
                            raw[i] = sum * win[i];
                        }
                    }
                    for (int i = 0; i < 18; ++i) {
                        float val = raw[i] + overlap_[ch][sb][i];
                        if ((sb & 1) != 0 && (i & 1) != 0) val = -val;
                        sb_out[sb][i] = val;
                        overlap_[ch][sb][i] = raw[18 + i];
                    }
                }

                // 4. 32-band Polyphase Synthesis Filterbank (18 * 32 = 576 PCM samples per granule)
                const size_t gr_base = static_cast<size_t>(gr) * 576u;
                for (int t = 0; t < 18; ++t) {
                    v_off_[ch] = (v_off_[ch] - 64) & 1023;
                    const int vbase = v_off_[ch];
                    float* vdst = v_buf_[ch] + vbase;
                    for (int i = 0; i < 64; ++i) {
                        float sum = 0.0f;
                        for (int k = 0; k < 32; ++k) sum += syn_cos_[i][k] * sb_out[k][t];
                        vdst[i] = sum;
                    }
                    for (int j = 0; j < 32; ++j) {
                        float acc = 0.0f;
                        for (int i = 0; i < 8; ++i) {
                            const int idx0 = (vbase + i * 128 + j) & 1023;
                            const int idx1 = (vbase + i * 128 + 96 + j) & 1023;
                            acc += v_buf_[ch][idx0] * syn_d_[i * 64 + j];
                            acc += v_buf_[ch][idx1] * syn_d_[i * 64 + 32 + j];
                        }
                        const size_t fidx = gr_base + static_cast<size_t>(t) * 32u + static_cast<size_t>(j);
                        out.samples[fidx * hdr.channels + ch] = std::clamp(acc, -1.0f, 1.0f);
                    }
                }
            }
        }

        ++frames_decoded_;
        return true;
    }

private:
    float cs_[8]{};
    float ca_[8]{};
    float win36_[4][36]{};
    float win12_[12]{};
    float cos36_[36][18]{};
    float cos12_[12][6]{};
    float syn_cos_[64][32]{};
    float syn_d_[512]{};
    float pow43_[65]{};

    std::vector<uint8_t> reservoir_;
    std::vector<uint8_t> main_buf_;
    float overlap_[2][32][18]{};
    float v_buf_[2][1024]{};
    int   v_off_[2]{0, 0};
    uint64_t frames_decoded_ = 0;
};

} // namespace mp3_iso

// ============================================================================
// Continuous Phase-Preserving Resampler to 48 kHz Stereo Float32
// ============================================================================
class LiveResampler {
public:
    void reset() {
        src_rate_ = 0;
        has_prev_ = false;
        prev_l_ = 0.0f;
        prev_r_ = 0.0f;
        phase_ = 0.0;
    }

    void push_frame(const media::AudioFrame& src, std::vector<float>& out) {
        if (!src.valid()) return;
        const uint32_t sr = src.sample_rate;
        const uint32_t ch = src.channels;
        const uint32_t nf = src.frames;

        if (sr == kLiveOutRate && ch == kLiveOutChannels) {
            const size_t old_sz = out.size();
            out.resize(old_sz + static_cast<size_t>(nf) * 2u);
            for (size_t i = 0; i < static_cast<size_t>(nf) * 2u; ++i) {
                out[old_sz + i] = std::clamp(src.samples[i], -1.0f, 1.0f);
            }
            prev_l_ = src.samples[static_cast<size_t>(nf - 1u) * 2u];
            prev_r_ = src.samples[static_cast<size_t>(nf - 1u) * 2u + 1u];
            has_prev_ = true;
            src_rate_ = sr;
            phase_ = 0.0;
            return;
        }

        if (src_rate_ != sr) {
            src_rate_ = sr;
            has_prev_ = false;
            phase_ = 0.0;
        }

        auto get_lr = [&](int idx, float& l, float& r) {
            if (idx < 0) {
                l = prev_l_;
                r = prev_r_;
                return;
            }
            const uint32_t ui = std::min<uint32_t>(static_cast<uint32_t>(idx), nf - 1u);
            const float* p = src.samples.data() + static_cast<size_t>(ui) * ch;
            l = p[0];
            r = (ch >= 2u) ? p[1] : p[0];
        };

        const double step = static_cast<double>(sr) / static_cast<double>(kLiveOutRate);
        double pos = has_prev_ ? (phase_ - 1.0) : phase_;
        const double limit = static_cast<double>(nf - 1u);
        while (pos <= limit + 1e-9) {
            const int i0 = static_cast<int>(std::floor(pos));
            const int i1 = i0 + 1;
            const float frac = static_cast<float>(pos - static_cast<double>(i0));
            float l0 = 0.0f, r0 = 0.0f, l1 = 0.0f, r1 = 0.0f;
            get_lr(i0, l0, r0);
            get_lr(i1, l1, r1);
            out.push_back(std::clamp(l0 + (l1 - l0) * frac, -1.0f, 1.0f));
            out.push_back(std::clamp(r0 + (r1 - r0) * frac, -1.0f, 1.0f));
            pos += step;
        }
        phase_ = pos - limit;
        get_lr(static_cast<int>(nf - 1u), prev_l_, prev_r_);
        has_prev_ = true;
    }

private:
    uint32_t src_rate_ = 0;
    bool     has_prev_ = false;
    float    prev_l_ = 0.0f;
    float    prev_r_ = 0.0f;
    double   phase_ = 0.0;
};

// ============================================================================
// Incremental Bounded-Memory Live Audio Stream Decoder
// Supports raw MP3 (Icecast/Shoutcast), ADTS AAC, Ogg (Opus/FLAC), FLAC, WAV
// ============================================================================
class LiveAudioStreamDecoder {
public:
    enum class Format : uint8_t { Auto = 0, Mp3, AdtsAac, Ogg, Flac, Wav };

    void reset(std::string_view mime_hint = {}) {
        in_.clear();
        in_pos_ = 0;
        fmt_ = Format::Auto;
        id3_skip_rem_ = 0;
        mp3_synced_ = false;
        mp3_.reset();
        aac_.reset();
        ogg_dec_.reset();
        ogg_pkt_.clear();
        ogg_has_serial_ = false;
        ogg_serial_ = 0;
        ogg_stream_ready_ = false;
        flac_dec_.reset();
        flac_header_done_ = false;
        wav_dec_.reset();
        wav_header_done_ = false;
        wav_block_align_ = 0;
        icy_metaint_ = 0;
        icy_audio_rem_ = 0;
        icy_meta_rem_ = 0;
        icy_expect_len_ = false;
        resampler_.reset();
        set_mime_hint(mime_hint);
    }

    void set_mime_hint(std::string_view mime_hint) {
        if (mime_hint.empty()) return;
        mime_hint_ = std::string(mime_hint);
        if (fmt_ != Format::Auto) return;
        if (ascii_contains_icase(mime_hint, "mpeg") || ascii_contains_icase(mime_hint, "mp3")) {
            fmt_ = Format::Mp3;
        } else if (ascii_contains_icase(mime_hint, "aac")) {
            fmt_ = Format::AdtsAac;
        } else if (ascii_contains_icase(mime_hint, "ogg") || ascii_contains_icase(mime_hint, "opus")) {
            fmt_ = Format::Ogg;
        } else if (ascii_contains_icase(mime_hint, "flac")) {
            fmt_ = Format::Flac;
        } else if (ascii_contains_icase(mime_hint, "wav") || ascii_contains_icase(mime_hint, "wave")) {
            fmt_ = Format::Wav;
        }
    }

    void set_icy_metaint(size_t metaint) {
        icy_metaint_ = metaint;
        icy_audio_rem_ = metaint;
        icy_meta_rem_ = 0;
        icy_expect_len_ = false;
    }

    size_t buffered_input_bytes() const {
        return (in_.size() >= in_pos_) ? (in_.size() - in_pos_) : 0u;
    }

    size_t push(const uint8_t* data, size_t len, std::string_view mime_hint, std::vector<float>& out_pcm) {
        if (!data || len == 0) return 0;
        if (!mime_hint.empty()) set_mime_hint(mime_hint);

        const size_t before_samples = out_pcm.size();
        // Feed in bounded slices so huge single pushes never blow up the rolling input buffer
        size_t off = 0;
        while (off < len) {
            const size_t step = std::min<size_t>(len - off, 32768u);
            append_input_icy_stripped(data + off, step);
            off += step;
            decode_available(out_pcm);
            enforce_input_bound();
        }
        return (out_pcm.size() - before_samples) / kLiveOutChannels;
    }

private:
    const uint8_t* cur_data() const { return in_.data() + in_pos_; }
    size_t cur_avail() const { return (in_.size() >= in_pos_) ? (in_.size() - in_pos_) : 0u; }

    void consume(size_t n) {
        in_pos_ = std::min(in_.size(), in_pos_ + n);
        if (in_pos_ == in_.size()) {
            in_.clear();
            in_pos_ = 0;
        } else if (in_pos_ >= 16384u && in_pos_ * 2u >= in_.size()) {
            in_.erase(in_.begin(), in_.begin() + static_cast<std::ptrdiff_t>(in_pos_));
            in_pos_ = 0;
        }
    }

    void enforce_input_bound() {
        const size_t avail = cur_avail();
        if (avail > kLiveMaxInputBytes) {
            consume(avail - (kLiveMaxInputBytes / 2u));
            mp3_synced_ = false;
        }
        if (in_pos_ > 0 && in_.size() > kLiveMaxInputBytes) {
            in_.erase(in_.begin(), in_.begin() + static_cast<std::ptrdiff_t>(in_pos_));
            in_pos_ = 0;
        }
        if (in_.capacity() > kLiveMaxInputBytes * 2u && in_.size() < 32768u) {
            std::vector<uint8_t>(in_.begin() + static_cast<std::ptrdiff_t>(in_pos_), in_.end()).swap(in_);
            in_pos_ = 0;
        }
    }

    void append_input_icy_stripped(const uint8_t* data, size_t len) {
        if (icy_metaint_ == 0u) {
            in_.insert(in_.end(), data, data + len);
            return;
        }
        size_t p = 0;
        while (p < len) {
            if (icy_meta_rem_ > 0u) {
                const size_t skip = std::min(len - p, icy_meta_rem_);
                p += skip;
                icy_meta_rem_ -= skip;
                if (icy_meta_rem_ == 0u) icy_audio_rem_ = icy_metaint_;
            } else if (icy_expect_len_) {
                icy_meta_rem_ = static_cast<size_t>(data[p++]) * 16u;
                icy_expect_len_ = false;
                if (icy_meta_rem_ == 0u) icy_audio_rem_ = icy_metaint_;
            } else {
                const size_t take = std::min(len - p, icy_audio_rem_);
                if (take > 0u) {
                    in_.insert(in_.end(), data + p, data + p + take);
                    p += take;
                    icy_audio_rem_ -= take;
                }
                if (icy_audio_rem_ == 0u) icy_expect_len_ = true;
            }
        }
    }

    void skip_id3v2() {
        while (true) {
            if (id3_skip_rem_ > 0u) {
                const size_t skip = std::min(cur_avail(), id3_skip_rem_);
                consume(skip);
                id3_skip_rem_ -= skip;
                if (id3_skip_rem_ > 0u) return;
            }
            if (cur_avail() < 10u) return;
            const uint8_t* p = cur_data();
            if (p[0] == 'I' && p[1] == 'D' && p[2] == '3' && p[3] < 0xFFu && p[4] < 0xFFu &&
                (p[6] & 0x80u) == 0u && (p[7] & 0x80u) == 0u && (p[8] & 0x80u) == 0u && (p[9] & 0x80u) == 0u) {
                size_t tag_sz = (static_cast<size_t>(p[6] & 0x7Fu) << 21) |
                                (static_cast<size_t>(p[7] & 0x7Fu) << 14) |
                                (static_cast<size_t>(p[8] & 0x7Fu) << 7)  |
                                 static_cast<size_t>(p[9] & 0x7Fu);
                tag_sz += 10u + ((p[5] & 0x10u) ? 10u : 0u);
                id3_skip_rem_ = tag_sz;
            } else {
                return;
            }
        }
    }

    void detect_format() {
        if (fmt_ != Format::Auto) return;
        skip_id3v2();
        const size_t avail = cur_avail();
        if (avail < 4u) return;
        const uint8_t* p = cur_data();
        if (std::memcmp(p, "OggS", 4) == 0) {
            fmt_ = Format::Ogg;
        } else if (std::memcmp(p, "fLaC", 4) == 0) {
            fmt_ = Format::Flac;
        } else if (avail >= 12u && std::memcmp(p, "RIFF", 4) == 0 && std::memcmp(p + 8, "WAVE", 4) == 0) {
            fmt_ = Format::Wav;
        } else if (p[0] == 0xFFu && (p[1] & 0xF6u) == 0xF0u) {
            fmt_ = Format::AdtsAac;
        } else {
            mp3_iso::FrameHeader hdr;
            if (mp3_iso::parse_header(p, hdr)) {
                fmt_ = Format::Mp3;
            } else if (avail >= 16u) {
                // Scan forward slightly to distinguish MP3 vs ADTS AAC after mid-stream junk
                for (size_t i = 1; i + 7u <= std::min<size_t>(avail, 4096u); ++i) {
                    if (mp3_iso::parse_header(p + i, hdr)) {
                        fmt_ = Format::Mp3;
                        return;
                    }
                    if (p[i] == 0xFFu && (p[i + 1] & 0xF6u) == 0xF0u) {
                        fmt_ = Format::AdtsAac;
                        return;
                    }
                }
            }
        }
    }

    void decode_available(std::vector<float>& out_pcm) {
        detect_format();
        switch (fmt_) {
        case Format::Mp3:     decode_mp3(out_pcm); break;
        case Format::AdtsAac: decode_adts_aac(out_pcm); break;
        case Format::Ogg:     decode_ogg(out_pcm); break;
        case Format::Flac:    decode_flac(out_pcm); break;
        case Format::Wav:     decode_wav(out_pcm); break;
        case Format::Auto:    break;
        }
    }

    void decode_mp3(std::vector<float>& out_pcm) {
        media::AudioFrame af;
        while (true) {
            skip_id3v2();
            if (id3_skip_rem_ > 0u) return;
            const size_t avail = cur_avail();
            if (avail < 4u) return;
            const uint8_t* p = cur_data();

            mp3_iso::FrameHeader hdr;
            if (!mp3_iso::parse_header(p, hdr)) {
                // Advance to next potential 0xFF sync byte (or ID3 tag)
                size_t scan = 1;
                while (scan < avail && p[scan] != 0xFFu && p[scan] != 'I') ++scan;
                consume(scan);
                mp3_synced_ = false;
                continue;
            }

            if (avail < hdr.frame_bytes) return; // wait for rest of frame

            // Before initial lock, confirm a matching second MPEG header follows immediately
            // so random bytes containing 0xFFE? never false-sync.
            if (!mp3_synced_) {
                if (avail < hdr.frame_bytes + 4u) return;
                mp3_iso::FrameHeader next_hdr;
                if (!mp3_iso::parse_header(p + hdr.frame_bytes, next_hdr) ||
                    next_hdr.sample_rate != hdr.sample_rate ||
                    next_hdr.lsf != hdr.lsf) {
                    consume(1u);
                    continue;
                }
                mp3_synced_ = true;
            }

            if (mp3_.decode_frame(p, hdr.frame_bytes, hdr, af) && af.valid()) {
                resampler_.push_frame(af, out_pcm);
            }
            consume(hdr.frame_bytes);
        }
    }

    void decode_adts_aac(std::vector<float>& out_pcm) {
        media::AudioFrame af;
        while (true) {
            skip_id3v2();
            if (id3_skip_rem_ > 0u) return;
            const size_t avail = cur_avail();
            if (avail < 7u) return;
            const uint8_t* p = cur_data();

            if (p[0] != 0xFFu || (p[1] & 0xF6u) != 0xF0u) {
                size_t scan = 1;
                while (scan < avail && p[scan] != 0xFFu) ++scan;
                consume(scan);
                continue;
            }
            const uint8_t sr_idx = static_cast<uint8_t>((p[2] >> 2) & 0x0Fu);
            const uint8_t ch_cfg = static_cast<uint8_t>(((p[2] & 1u) << 2) | ((p[3] >> 6) & 3u));
            const size_t flen = (static_cast<size_t>(p[3] & 3u) << 11) |
                                (static_cast<size_t>(p[4]) << 3) |
                                 static_cast<size_t>((p[5] >> 5) & 7u);
            const size_t min_hdr = ((p[1] & 1u) == 0u) ? 9u : 7u;
            if (sr_idx >= 13u || flen < min_hdr || flen > 8192u) {
                consume(1u);
                continue;
            }
            if (avail < flen) return;

            if (!aac_) {
                media::StreamInfo si;
                si.type = media::MediaType::Audio;
                si.codec = media::CodecId::Aac;
                si.sample_rate = media::aac_detail::kSampleRates[sr_idx];
                si.channels = (ch_cfg > 0u) ? ch_cfg : 2u;
                auto dec = std::make_unique<media::AacAudioDecoder>();
                if (dec->open(si)) aac_ = std::move(dec);
            }
            if (aac_) {
                media::Packet pkt;
                pkt.data.assign(p, p + flen);
                if (aac_->decode(pkt, af) && af.valid()) {
                    resampler_.push_frame(af, out_pcm);
                }
            }
            consume(flen);
        }
    }

    void decode_ogg(std::vector<float>& out_pcm) {
        media::AudioFrame af;
        while (true) {
            const size_t avail = cur_avail();
            if (avail < 27u) return;
            const uint8_t* p = cur_data();
            if (std::memcmp(p, "OggS", 4) != 0) {
                size_t scan = 1;
                while (scan + 4u <= avail && std::memcmp(p + scan, "OggS", 4) != 0) ++scan;
                consume(scan);
                continue;
            }
            const uint8_t hdr_type = p[5];
            const uint32_t serial = abi::rd_le32(p + 14);
            const uint8_t nsegs = p[26];
            if (avail < 27u + static_cast<size_t>(nsegs)) return;
            size_t body_len = 0;
            for (uint8_t i = 0; i < nsegs; ++i) body_len += p[27u + i];
            const size_t page_len = 27u + static_cast<size_t>(nsegs) + body_len;
            if (avail < page_len) return;

            // Handle chained Ogg streams (common in Icecast Ogg radio between tracks!)
            if ((hdr_type & 0x02u) != 0u) {
                ogg_has_serial_ = true;
                ogg_serial_ = serial;
                ogg_pkt_.clear();
                ogg_dec_.reset();
                ogg_stream_ready_ = false;
            }

            if (ogg_has_serial_ && serial == ogg_serial_) {
                size_t off = 27u + static_cast<size_t>(nsegs);
                if ((hdr_type & 0x01u) == 0u) ogg_pkt_.clear();
                for (uint8_t i = 0; i < nsegs; ++i) {
                    const uint8_t slen = p[27u + i];
                    if (slen > 0u && ogg_pkt_.size() + slen <= 128u * 1024u) {
                        ogg_pkt_.insert(ogg_pkt_.end(), p + off, p + off + slen);
                    }
                    off += slen;
                    if (slen < 255u) {
                        handle_ogg_packet(ogg_pkt_, af, out_pcm);
                        ogg_pkt_.clear();
                    }
                }
            }
            consume(page_len);
        }
    }

    void handle_ogg_packet(const std::vector<uint8_t>& pkt_bytes,
                           media::AudioFrame& af,
                           std::vector<float>& out_pcm) {
        if (pkt_bytes.empty()) return;
        if (!ogg_stream_ready_) {
            if (pkt_bytes.size() >= 19u && std::memcmp(pkt_bytes.data(), "OpusHead", 8) == 0) {
                media::StreamInfo si;
                si.type = media::MediaType::Audio;
                si.codec = media::CodecId::Opus;
                si.channels = pkt_bytes[9];
                si.sample_rate = 48000u;
                si.extradata = pkt_bytes;
                ogg_dec_ = media::create_audio_decoder(si);
                ogg_stream_ready_ = (ogg_dec_ != nullptr);
                return;
            }
            if (pkt_bytes.size() >= 51u && pkt_bytes[0] == 0x7Fu &&
                std::memcmp(pkt_bytes.data() + 1, "FLAC", 4) == 0 &&
                std::memcmp(pkt_bytes.data() + 9, "fLaC", 4) == 0) {
                media::StreamInfo si;
                si.type = media::MediaType::Audio;
                si.codec = media::CodecId::Flac;
                si.extradata.assign(pkt_bytes.begin() + 17, pkt_bytes.begin() + 51);
                ogg_dec_ = media::create_audio_decoder(si);
                ogg_stream_ready_ = (ogg_dec_ != nullptr);
                return;
            }
            return;
        }
        // Skip comment/metadata packets
        if (pkt_bytes.size() >= 8u && std::memcmp(pkt_bytes.data(), "OpusTags", 8) == 0) return;
        if (pkt_bytes.size() >= 4u && (pkt_bytes[0] & 0x7Fu) == 4u && ogg_dec_) {
            // Possible OggFLAC VORBIS_COMMENT metadata packet before audio frames
            if (pkt_bytes.size() >= 8u && pkt_bytes[0] != 0xFFu) return;
        }
        if (ogg_dec_) {
            media::Packet pkt;
            pkt.data = pkt_bytes;
            if (ogg_dec_->decode(pkt, af) && af.valid()) {
                resampler_.push_frame(af, out_pcm);
            }
        }
    }

    void decode_flac(std::vector<float>& out_pcm) {
        if (!flac_header_done_) {
            const size_t avail = cur_avail();
            if (avail < 4u) return;
            const uint8_t* p = cur_data();
            if (std::memcmp(p, "fLaC", 4) != 0) { consume(1u); return; }
            size_t pos = 4u;
            std::vector<uint8_t> streaminfo;
            bool last = false;
            while (!last) {
                if (pos + 4u > avail) return; // wait for complete metadata blocks
                last = (p[pos] & 0x80u) != 0u;
                const uint8_t mtype = static_cast<uint8_t>(p[pos] & 0x7Fu);
                const size_t mlen = (static_cast<size_t>(p[pos + 1]) << 16) |
                                    (static_cast<size_t>(p[pos + 2]) << 8) |
                                     static_cast<size_t>(p[pos + 3]);
                pos += 4u;
                if (pos + mlen > avail) return;
                if (mtype == 0u && mlen >= 34u) {
                    streaminfo.assign(p + pos, p + pos + 34u);
                }
                pos += mlen;
            }
            if (!streaminfo.empty()) {
                media::StreamInfo si;
                si.type = media::MediaType::Audio;
                si.codec = media::CodecId::Flac;
                si.extradata = std::move(streaminfo);
                auto dec = std::make_unique<media::FlacAudioDecoder>();
                if (dec->open(si)) flac_dec_ = std::move(dec);
            }
            consume(pos);
            flac_header_done_ = true;
        }
        if (!flac_dec_) return;
        media::AudioFrame af;
        while (cur_avail() >= 16u) {
            const uint8_t* p = cur_data();
            const size_t avail = cur_avail();
            if (p[0] != 0xFFu || (p[1] & 0xFEu) != 0xF8u) { consume(1u); continue; }
            // Find next FLAC frame sync to slice a complete frame cleanly
            size_t next = 6u;
            bool found = false;
            for (; next + 2u <= avail; ++next) {
                if (p[next] == 0xFFu && (p[next + 1] & 0xFEu) == 0xF8u) {
                    media::Packet pkt;
                    pkt.data.assign(p, p + next);
                    if (flac_dec_->decode(pkt, af) && af.valid()) {
                        resampler_.push_frame(af, out_pcm);
                        consume(next);
                        found = true;
                        break;
                    }
                }
            }
            if (!found) return;
        }
    }

    void decode_wav(std::vector<float>& out_pcm) {
        if (!wav_header_done_) {
            const size_t avail = cur_avail();
            if (avail < 12u) return;
            const uint8_t* p = cur_data();
            if (std::memcmp(p, "RIFF", 4) != 0 || std::memcmp(p + 8, "WAVE", 4) != 0) {
                consume(1u);
                return;
            }
            size_t pos = 12u;
            uint16_t fmt_tag = 0, ch = 0, bps = 0, block_align = 0;
            uint32_t sr = 0;
            bool got_fmt = false;
            while (pos + 8u <= avail) {
                const uint8_t* cid = p + pos;
                const uint32_t csz = abi::rd_le32(p + pos + 4u);
                pos += 8u;
                if (std::memcmp(cid, "data", 4) == 0) {
                    if (!got_fmt) { consume(pos); return; }
                    media::StreamInfo si;
                    si.type = media::MediaType::Audio;
                    si.sample_rate = sr;
                    si.channels = ch;
                    si.bits_per_sample = bps;
                    si.block_align = block_align;
                    if (fmt_tag == 1u && bps == 8u) si.codec = media::CodecId::PcmU8;
                    else if (fmt_tag == 1u && bps == 16u) si.codec = media::CodecId::PcmS16LE;
                    else if (fmt_tag == 1u && bps == 24u) si.codec = media::CodecId::PcmS24LE;
                    else if (fmt_tag == 1u && bps == 32u) si.codec = media::CodecId::PcmS32LE;
                    else if (fmt_tag == 3u && bps == 32u) si.codec = media::CodecId::PcmF32LE;
                    else if (fmt_tag == 6u) si.codec = media::CodecId::PcmAlaw;
                    else if (fmt_tag == 7u) si.codec = media::CodecId::PcmMulaw;
                    auto dec = std::make_unique<media::PcmAudioDecoder>();
                    if (sr >= 1000u && sr <= 768000u && dec->open(si)) {
                        wav_dec_ = std::move(dec);
                        wav_block_align_ = std::max<size_t>(1u, block_align ? block_align : (ch * std::max<uint16_t>(1u, bps / 8u)));
                    }
                    consume(pos);
                    wav_header_done_ = true;
                    break;
                }
                if (pos + csz > avail) return; // wait for complete chunk
                if (std::memcmp(cid, "fmt ", 4) == 0 && csz >= 16u) {
                    fmt_tag = abi::rd_le16(p + pos);
                    ch = abi::rd_le16(p + pos + 2u);
                    sr = abi::rd_le32(p + pos + 4u);
                    block_align = abi::rd_le16(p + pos + 12u);
                    bps = abi::rd_le16(p + pos + 14u);
                    got_fmt = true;
                }
                pos += csz + (csz & 1u);
            }
            if (!wav_header_done_) return;
        }
        if (!wav_dec_ || wav_block_align_ == 0u) return;
        const size_t avail = cur_avail();
        const size_t take = (avail / wav_block_align_) * wav_block_align_;
        if (take == 0u) return;
        media::Packet pkt;
        pkt.data.assign(cur_data(), cur_data() + take);
        media::AudioFrame af;
        if (wav_dec_->decode(pkt, af) && af.valid()) {
            resampler_.push_frame(af, out_pcm);
        }
        consume(take);
    }

    std::vector<uint8_t>                  in_;
    size_t                                in_pos_ = 0;
    Format                                fmt_ = Format::Auto;
    std::string                           mime_hint_;
    size_t                                id3_skip_rem_ = 0;
    bool                                  mp3_synced_ = false;
    mp3_iso::Mp3StreamDecoder             mp3_;
    std::unique_ptr<media::AacAudioDecoder> aac_;
    std::unique_ptr<media::AudioDecoder>  ogg_dec_;
    std::vector<uint8_t>                  ogg_pkt_;
    bool                                  ogg_has_serial_ = false;
    uint32_t                              ogg_serial_ = 0;
    bool                                  ogg_stream_ready_ = false;
    std::unique_ptr<media::FlacAudioDecoder> flac_dec_;
    bool                                  flac_header_done_ = false;
    std::unique_ptr<media::PcmAudioDecoder> wav_dec_;
    bool                                  wav_header_done_ = false;
    size_t                                wav_block_align_ = 0;
    size_t                                icy_metaint_ = 0;
    size_t                                icy_audio_rem_ = 0;
    size_t                                icy_meta_rem_ = 0;
    bool                                  icy_expect_len_ = false;
    LiveResampler                         resampler_;
};

struct AudioWindowPolicy {
    size_t target_ahead_frames;
    size_t low_water_frames;
    size_t critical_frames;
    size_t eager_frames;
    size_t bg_chunk_frames;
};

AudioWindowPolicy audio_window_policy(uint32_t rate) {
    const auto prof = active_memory_profile();
    const uint32_t r = rate ? rate : 48000u;
    if (prof.tier == DeviceTier::WatchULV) {
        return {
            static_cast<size_t>(r) * 2u,       // 2.0s max ahead (~768 KB)
            static_cast<size_t>(r),            // 1.0s low-water trigger
            static_cast<size_t>(r) / 6u,       // 0.16s sync rescue
            static_cast<size_t>(r) / 2u,       // 0.5s initial eager decode
            static_cast<size_t>(r) / 2u,       // 0.5s per background batch
        };
    }
    return {
        static_cast<size_t>(r) * 3u,           // 3.0s max ahead (~1.15 MB)
        static_cast<size_t>(r) * 3u / 2u,      // 1.5s low-water trigger
        static_cast<size_t>(r) / 5u,           // 0.2s sync rescue
        static_cast<size_t>(r) * 3u / 4u,      // 0.75s initial eager decode
        static_cast<size_t>(r) * 3u / 4u,      // 0.75s per background batch
    };
}

// True if the pipeline has a video track whose codec comes out right
bool plays_video(const media::MediaPipeline& pipe) {
    const media::StreamInfo* vs = pipe.video_stream();
    return pipe.has_video_decoder() && vs && decodes_video(vs->codec);
}

// Helper: step an open MediaPipeline's audio decoder for up to max_frames or max_ms,
// resampling chunks to (dst_rate, dst_ch) and splicing cleanly past skip_before_us / skip_packets.
struct AudioStepResult {
    std::vector<float> pcm;
    size_t frames = 0;
    int64_t end_us = 0;
    int64_t last_pkt_pts_us = -1;
    size_t packets = 0;
    double max_duration = 0.0;
    bool eof = false;
};

void step_audio_pipeline(media::MediaPipeline& pipe,
                         uint32_t dst_rate, uint32_t dst_ch,
                         size_t max_frames, int64_t max_ms,
                         int64_t resume_from_us,
                         int64_t skip_up_to_pkt_pts_us,
                         bool trim_overlap,
                         size_t skip_nop_packets,
                         AudioStepResult& res) {
    res = AudioStepResult{};
    res.end_us = resume_from_us;
    res.last_pkt_pts_us = skip_up_to_pkt_pts_us;
    if (!pipe.is_open() || !pipe.has_audio_decoder() || max_frames == 0) {
        res.eof = true;
        return;
    }

    const int64_t t0 = mono_ms();
    media::AudioFrame chunk;
    media::AudioFrame conv;
    bool got_a = false;
    size_t skipped_nop = 0;
    int64_t cur_us = resume_from_us;

    while (res.frames < max_frames) {
        if (res.frames > 0 && max_ms > 0 && (mono_ms() - t0) >= max_ms) break;
        if (!pipe.step(&chunk, &got_a, nullptr, nullptr)) {
            res.eof = true;
            break;
        }
        if (!got_a || !chunk.valid()) continue;

        const bool has_pts = (chunk.pts_us != media::kNoPts);
        if (!has_pts && skipped_nop < skip_nop_packets) {
            ++skipped_nop;
            continue;
        }
        if (trim_overlap && has_pts && skip_up_to_pkt_pts_us >= 0 && chunk.pts_us <= skip_up_to_pkt_pts_us) {
            continue; // Already decoded packet before MSE append/resume
        }
        ++res.packets;

        const media::AudioFrame* src_af = &chunk;
        if (chunk.sample_rate != dst_rate || chunk.channels != dst_ch) {
            media::AudioResampler::convert(chunk, dst_rate, dst_ch, 1.0f, conv);
            if (!conv.valid()) continue;
            src_af = &conv;
        }

        const int64_t chunk_dur_us = (dst_rate > 0)
            ? static_cast<int64_t>((static_cast<uint64_t>(src_af->frames) * 1000000ULL) / dst_rate)
            : 0;
        const int64_t chunk_pts_us = has_pts ? chunk.pts_us : cur_us;
        const int64_t chunk_end_us = chunk_pts_us + chunk_dur_us;

        size_t start_frame = 0;
        if (trim_overlap && has_pts && resume_from_us > 0) {
            if (chunk_pts_us < resume_from_us && chunk_end_us > resume_from_us) {
                int64_t ov_us = resume_from_us - chunk_pts_us;
                size_t ov_frames = static_cast<size_t>((static_cast<uint64_t>(ov_us) * dst_rate) / 1000000ULL);
                if (ov_frames < src_af->frames) start_frame = ov_frames;
            }
            trim_overlap = false;
        }

        const size_t take_frames = static_cast<size_t>(src_af->frames) - start_frame;
        if (take_frames == 0) continue;
        const size_t sample_off = start_frame * dst_ch;
        const size_t sample_cnt = take_frames * dst_ch;
        if (sample_off + sample_cnt > src_af->samples.size()) continue;

        res.pcm.insert(res.pcm.end(),
                       src_af->samples.data() + sample_off,
                       src_af->samples.data() + sample_off + sample_cnt);
        res.frames += take_frames;
        cur_us = std::max(cur_us, chunk_end_us);
        res.end_us = cur_us;
        if (has_pts) res.last_pkt_pts_us = chunk.pts_us;
        double end_sec = static_cast<double>(cur_us) * 1e-6;
        if (end_sec > res.max_duration) res.max_duration = end_sec;
    }
}

} // namespace

struct MediaElementPlayer::AsyncAudioState {
#ifndef BRWSR_KRNL
    std::mutex mu;
    std::condition_variable cv;
#endif
    bool in_flight = false;
    uint64_t generation = 0;
    uint64_t result_gen = 0;
    bool has_result = false;
    AudioStepResult result;
    std::unique_ptr<media::MediaPipeline> pipe;
};

struct MediaElementPlayer::AsyncVideoState {
    bool seeking = false;
    // An open demuxer borrows its input. Keep that allocation alive if an
    // append grows the vector while the decoder is reading the old prefix.
    std::vector<uint8_t> retained_input;
    double resume_at = 0.0;
    double presentation_time = 0.0;

    struct StepResult {
        std::deque<DecodedVideo> frames;
        size_t total_bytes = 0;
        uint32_t video_width = 0;
        uint32_t video_height = 0;
        double max_duration = 0.0;
        bool eof = false;
    };

    static void step_pipeline(media::MediaPipeline& pipe,
                              double last_pts_in,
                              size_t max_new_frames,
                              size_t max_new_bytes,
                              bool allow_first_over_budget,
                              int64_t max_ms,
                              StepResult& res) {
        res = StepResult{};
        if (!pipe.is_open() || !plays_video(pipe) || max_new_frames == 0) {
            res.eof = !pipe.is_open() || !plays_video(pipe);
            return;
        }

        const int64_t t0 = mono_ms();
        double last_pts = last_pts_in;
        size_t decoded_new = 0;
        size_t steps = 0;
        const size_t max_steps = std::max<size_t>(max_new_frames * 16u, 128u);
        media::VideoFrame vf;
        bool got_v = false;
        while (decoded_new < max_new_frames && steps < max_steps) {
            if ((!allow_first_over_budget || decoded_new > 0) && res.total_bytes >= max_new_bytes) break;
            if (decoded_new >= 1 && max_ms > 0 && (mono_ms() - t0) >= max_ms) break;
            const double start = mono_seconds();
            if (!pipe.step(nullptr, nullptr, &vf, &got_v)) {
                res.eof = true;
                break;
            }
            ++steps;
            if (!got_v || !vf.valid()) continue;
            const double decode_seconds = mono_seconds() - start;
            double pts = (vf.pts_us != media::kNoPts)
                             ? (static_cast<double>(vf.pts_us) * 1e-6)
                             : ((last_pts >= 0.0) ? (last_pts + 1.0 / 30.0) : 0.0);
            if (last_pts >= 0.0 && pts <= last_pts + 1e-4) continue;

            const size_t fbytes = vf.rgba.size();
            auto img = std::make_shared<Image>();
            img->width = static_cast<int>(vf.width);
            img->height = static_cast<int>(vf.height);
            img->rgba = std::move(vf.rgba);

            DecodedVideo dv;
            if (const auto* vs = pipe.video_stream()) {
                dv.codec = vs->codec;
                note_video_decode(dv.codec, vf.width, vf.height, decode_seconds);
            }
            dv.decode_seconds = decode_seconds;
            dv.pts_sec = pts;
            dv.w = vf.width;
            dv.h = vf.height;
            dv.byte_size = fbytes;
            dv.image = std::move(img);

            if (res.video_width == 0) {
                res.video_width = dv.w;
                res.video_height = dv.h;
            }
            double end_t = dv.pts_sec + std::max(0.033, static_cast<double>(vf.duration_us) * 1e-6);
            if (end_t > res.max_duration) res.max_duration = end_t;
            last_pts = dv.pts_sec;
            res.total_bytes += dv.byte_size;
            res.frames.push_back(std::move(dv));
            ++decoded_new;
        }
    }

#ifndef BRWSR_KRNL
    std::mutex mu;
    std::condition_variable cv;
#endif
    bool in_flight = false;
    uint64_t generation = 0;
    uint64_t result_gen = 0;
    bool has_result = false;
    StepResult result;
    std::unique_ptr<media::MediaPipeline> pipe;
};

struct MediaElementPlayer::LiveStreamState {
#ifndef BRWSR_KRNL
    std::mutex              mu;
    std::condition_variable cv;
    std::atomic<bool>       cancel{false};
    std::atomic<uint64_t>   cancel_gen{0};
    std::atomic<size_t>     total_decoded_frames{0};
    std::atomic<size_t>     input_buffered_bytes{0};
    std::thread             reader_thread;
#else
    size_t                  total_decoded_frames = 0;
    size_t                  input_buffered_bytes = 0;
#endif
    LiveAudioStreamDecoder  decoder;
    std::deque<float>       pending_pcm; // resampled 48kHz stereo float32 from HTTP reader
    bool                    has_audio = false;
    bool                    eof = false;
};

struct MediaElementPlayer::MseRawAudioState {
    LiveAudioStreamDecoder decoder;
    bool initialized = false;
};

bool decode_audio_bytes(const uint8_t* data, size_t len,
                        uint32_t& out_rate, uint32_t& out_channels,
                        std::vector<float>& out_pcm) {
    out_rate = 0;
    out_channels = 0;
    out_pcm.clear();
    if (!data || len == 0) return false;

    // 1. Container + codec pipeline (WAV, FLAC, Opus, AAC, MP4, WebM, Ogg)
    {
        media::MediaPipeline pipe;
        if (pipe.open(data, len)) {
            media::AudioFrame af;
            if (pipe.decode_all_audio(af) && af.valid()) {
                out_rate = af.sample_rate;
                out_channels = af.channels;
                out_pcm = std::move(af.samples);
                return true;
            }
        }
    }

    // 2. Fallback: raw streaming audio decoders (MP3, ADTS AAC, streaming Ogg/FLAC/WAV)
    {
        LiveAudioStreamDecoder dec;
        dec.reset({});
        std::vector<float> pcm;
        dec.push(data, len, {}, pcm);
        if (!pcm.empty()) {
            out_rate = kLiveOutRate;
            out_channels = kLiveOutChannels;
            out_pcm = std::move(pcm);
            return true;
        }
    }
    return false;
}

namespace {

// Smart append helper: handles sequential/chunked WAV seamlessly while preserving
// exact byte-level concatenation for fMP4 (ftyp/moov/moof/mdat), WebM, Ogg, FLAC, MP3, ADTS AAC.
void append_media_bytes_smart(std::vector<uint8_t>& buf, const uint8_t* data, size_t len) {
    if (!data || len == 0) return;
    if (buf.size() >= 44 && std::memcmp(buf.data(), "RIFF", 4) == 0 &&
        std::memcmp(buf.data() + 8, "WAVE", 4) == 0) {
        // Locate "data" chunk header in existing WAV buffer
        size_t p = 12;
        size_t data_hdr = 0;
        bool found_data = false;
        while (p + 8 <= buf.size()) {
            uint32_t csz = abi::rd_le32(buf.data() + p + 4);
            if (std::memcmp(buf.data() + p, "data", 4) == 0) {
                data_hdr = p;
                found_data = true;
                break;
            }
            size_t next = p + 8 + static_cast<size_t>(csz) + (csz & 1u);
            if (next <= p || next > buf.size()) break;
            p = next;
        }
        if (found_data) {
            const uint8_t* payload = data;
            size_t payload_len = len;
            // If incoming segment is itself a standalone WAV, extract its "data" payload
            if (len >= 44 && std::memcmp(data, "RIFF", 4) == 0 && std::memcmp(data + 8, "WAVE", 4) == 0) {
                size_t q = 12;
                while (q + 8 <= len) {
                    uint32_t csz = abi::rd_le32(data + q + 4);
                    size_t body = q + 8;
                    if (body > len) break;
                    size_t avail = std::min<size_t>(csz, len - body);
                    if (std::memcmp(data + q, "data", 4) == 0) {
                        payload = data + body;
                        payload_len = avail;
                        break;
                    }
                    q = body + avail + (avail & 1u);
                }
            }
            buf.insert(buf.end(), payload, payload + payload_len);
            const uint32_t riff_sz = static_cast<uint32_t>(std::min<size_t>(buf.size() - 8, 0xFFFFFFFFu));
            const uint32_t data_sz = static_cast<uint32_t>(std::min<size_t>(buf.size() - (data_hdr + 8), 0xFFFFFFFFu));
            abi::wr_le32(buf.data() + 4, riff_sz);
            abi::wr_le32(buf.data() + data_hdr + 4, data_sz);
            return;
        }
    }
    buf.insert(buf.end(), data, data + len);
}

} // namespace

bool MseRegistry::is_type_supported(std::string_view mime) { return mse_type_supported(mime); }

void MseRegistry::merge_range(std::vector<TimeRange>& ranges, double start, double end) {
    if (!std::isfinite(start) || !std::isfinite(end)) return;
    start = std::max(0.0, start);
    if (end <= start + 1.0e-6) return;
    ranges.push_back(TimeRange{start, end});
    std::sort(ranges.begin(), ranges.end(), [](const TimeRange& a, const TimeRange& b) {
        return a.start < b.start;
    });
    std::vector<TimeRange> merged;
    merged.reserve(ranges.size());
    constexpr double kContiguousEps = 0.025; // merge adjacent 20ms packet boundaries cleanly
    for (const auto& r : ranges) {
        if (merged.empty() || r.start > merged.back().end + kContiguousEps) {
            merged.push_back(r);
        } else {
            if (r.end > merged.back().end) merged.back().end = r.end;
        }
    }
    ranges = std::move(merged);
}

void MseRegistry::erase_range(std::vector<TimeRange>& ranges, double start, double end) {
    if (!std::isfinite(start) || !std::isfinite(end)) return;
    start = std::max(0.0, start);
    if (end <= start + 1.0e-6) return;
    std::vector<TimeRange> out;
    out.reserve(ranges.size() + 1);
    for (const auto& r : ranges) {
        if (r.end <= start + 1.0e-6 || r.start >= end - 1.0e-6) {
            out.push_back(r);
        } else {
            if (r.start < start - 1.0e-6) out.push_back(TimeRange{r.start, start});
            if (r.end > end + 1.0e-6) out.push_back(TimeRange{end, r.end});
        }
    }
    ranges = std::move(out);
}

uint32_t MseRegistry::create_media_source() {
    MediaSourceEntry e;
    e.id = _next_ms_id++;
    _sources.push_back(std::move(e));
    return _sources.back().id;
}

void MseRegistry::register_blob_url(const std::string& url, uint32_t ms_id) {
    if (url.empty() || ms_id == 0) return;
    if (auto* ms = find_media_source(ms_id)) ms->blob_url = url;
    for (auto& kv : _blob_urls) {
        if (kv.first == url) { kv.second = ms_id; return; }
    }
    _blob_urls.push_back({url, ms_id});
}

void MseRegistry::revoke_blob_url(std::string_view url) {
    _blob_urls.erase(
        std::remove_if(_blob_urls.begin(), _blob_urls.end(),
                       [url](const auto& kv) { return kv.first == url; }),
        _blob_urls.end());
}

uint32_t MseRegistry::lookup_blob_url(std::string_view url) const {
    for (const auto& kv : _blob_urls) {
        if (kv.first == url) return kv.second;
    }
    return 0;
}

MseRegistry::MediaSourceEntry* MseRegistry::find_media_source(uint32_t ms_id) {
    for (auto& s : _sources) {
        if (s.id == ms_id) return &s;
    }
    return nullptr;
}

const MseRegistry::MediaSourceEntry* MseRegistry::find_media_source(uint32_t ms_id) const {
    for (const auto& s : _sources) {
        if (s.id == ms_id) return &s;
    }
    return nullptr;
}

MseRegistry::SourceBufferEntry* MseRegistry::find_source_buffer(uint32_t ms_id, uint32_t sb_id) {
    auto* ms = find_media_source(ms_id);
    if (!ms) return nullptr;
    for (auto& sb : ms->source_buffers) {
        if (sb.id == sb_id) return &sb;
    }
    return nullptr;
}

const MseRegistry::SourceBufferEntry* MseRegistry::find_source_buffer(uint32_t ms_id, uint32_t sb_id) const {
    const auto* ms = find_media_source(ms_id);
    if (!ms) return nullptr;
    for (const auto& sb : ms->source_buffers) {
        if (sb.id == sb_id) return &sb;
    }
    return nullptr;
}

uint32_t MseRegistry::add_source_buffer(uint32_t ms_id, std::string_view mime) {
    auto* ms = find_media_source(ms_id);
    if (!ms) return 0;
    SourceBufferEntry sb;
    sb.id = _next_sb_id++;
    sb.mime_type = std::string(mime);
    ms->source_buffers.push_back(std::move(sb));
    return ms->source_buffers.back().id;
}

bool MseRegistry::remove_source_buffer(uint32_t ms_id, uint32_t sb_id) {
    auto* ms = find_media_source(ms_id);
    if (!ms) return false;
    auto it = std::find_if(ms->source_buffers.begin(), ms->source_buffers.end(),
                           [sb_id](const SourceBufferEntry& sb) { return sb.id == sb_id; });
    if (it == ms->source_buffers.end()) return false;
    ms->source_buffers.erase(it);
    return true;
}

bool MseRegistry::attach_node(uint32_t ms_id, Node* node) {
    auto* ms = find_media_source(ms_id);
    if (!ms || !node) return false;
    ms->attached_node = node;
    ms->ready_state = "open";
    ms->eos = false;
    return true;
}

void MseRegistry::detach_node(const Node* node) {
    if (!node) return;
    for (auto& ms : _sources) {
        if (ms.attached_node == node) {
            ms.attached_node = nullptr;
            ms.ready_state = "closed";
        }
    }
}

void MseRegistry::clear() {
    _sources.clear();
    _blob_urls.clear();
}

MediaElementPlayer::MediaElementPlayer()
    : _audio_async(std::make_shared<AsyncAudioState>()),
      _video_async(std::make_shared<AsyncVideoState>()) {}

MediaElementPlayer::~MediaElementPlayer() {
    stop_live_stream();
    wait_audio_worker();
    wait_video_worker();
}

void MediaElementPlayer::wait_audio_worker() {
    if (!_audio_async) return;
#ifndef BRWSR_KRNL
    std::unique_lock<std::mutex> lk(_audio_async->mu);
    ++_audio_async->generation;
    _audio_async->cv.wait(lk, [&]() { return !_audio_async->in_flight; });
    if (_audio_async->pipe && !_audio_pipe) {
        _audio_pipe = std::move(_audio_async->pipe);
    } else {
        _audio_async->pipe.reset();
    }
    _audio_async->has_result = false;
    _audio_async->result = AudioStepResult{};
#else
    ++_audio_async->generation;
    _audio_async->has_result = false;
    _audio_async->pipe.reset();
#endif
}

void MediaElementPlayer::harvest_audio_worker() {
    if (!_audio_async) return;
    AudioStepResult harvested;
    bool got = false;
#ifndef BRWSR_KRNL
    {
        std::lock_guard<std::mutex> lk(_audio_async->mu);
        if (_audio_async->in_flight || !_audio_async->has_result) return;
        if (_audio_async->result_gen == _audio_async->generation) {
            harvested = std::move(_audio_async->result);
            if (_audio_async->pipe) _audio_pipe = std::move(_audio_async->pipe);
            got = true;
        } else {
            _audio_async->pipe.reset();
        }
        _audio_async->has_result = false;
        _audio_async->result = AudioStepResult{};
    }
#else
    if (!_audio_async->has_result) return;
    if (_audio_async->result_gen == _audio_async->generation) {
        harvested = std::move(_audio_async->result);
        if (_audio_async->pipe) _audio_pipe = std::move(_audio_async->pipe);
        got = true;
    }
    _audio_async->has_result = false;
    _audio_async->result = AudioStepResult{};
#endif
    if (!got) return;
    if (!harvested.pcm.empty()) {
        for (float s : harvested.pcm) _audio_pcm.push_back(s);
        _audio_decoded_end_us = std::max(_audio_decoded_end_us, harvested.end_us);
        if (harvested.last_pkt_pts_us >= 0) _audio_last_pkt_pts_us = harvested.last_pkt_pts_us;
        _audio_packets_decoded += harvested.packets;
        const size_t end_frame = _audio_base_frame + buffered_audio_frames();
        if (end_frame > _audio_decoded_total_frames) _audio_decoded_total_frames = end_frame;
        if (harvested.max_duration > duration) duration = harvested.max_duration;
    }
    if (harvested.eof) {
        _audio_eof = true;
        double adur = static_cast<double>(_audio_base_frame + buffered_audio_frames()) /
                      static_cast<double>(std::max<uint32_t>(1u, _audio_rate));
        if (adur > duration) duration = adur;
    }
}

const std::vector<uint8_t>& MediaElementPlayer::active_audio_buf() const {
    return !_audio_raw.empty() ? _audio_raw : _raw;
}

bool MediaElementPlayer::open_audio_pipe_locked(std::unique_ptr<media::MediaPipeline>& pipe,
                                                const std::vector<uint8_t>& buf, int64_t seek_us_pos) {
    if (buf.empty()) return false;
    pipe = std::make_unique<media::MediaPipeline>();
    if (!pipe->open(buf.data(), buf.size())) {
        pipe.reset();
        return false;
    }
    double d = static_cast<double>(pipe->duration_us()) * 1e-6;
    if (d > duration) duration = d;
    if (!pipe->has_audio_decoder()) {
        pipe.reset();
        return false;
    }
    pipe->seek_us(std::max<int64_t>(0, seek_us_pos));
    return true;
}

void MediaElementPlayer::discard_consumed_audio() {
    if (_audio_ch == 0 || _audio_pcm.empty()) return;
    if (_audio_cursor_frame <= _audio_base_frame) return;
    const size_t buffered = _audio_pcm.size() / _audio_ch;
    const size_t consumed = std::min(buffered, _audio_cursor_frame - _audio_base_frame);
    if (consumed == 0) return;
    const size_t drop_samples = consumed * _audio_ch;
    for (size_t i = 0; i < drop_samples && !_audio_pcm.empty(); ++i) _audio_pcm.pop_front();
    _audio_base_frame += consumed;
}

void MediaElementPlayer::reset_audio_stream(double seek_sec) {
    wait_audio_worker();
    _audio_pcm.clear();
    _audio_pipe.reset();
    _audio_pipe_data = nullptr;
    _audio_pipe_size = 0;
    _audio_eof = false;
    _audio_buf_dirty = true;
    const double clamped = std::max(0.0, seek_sec);
    _audio_base_frame = static_cast<size_t>(clamped * static_cast<double>(_audio_rate));
    _audio_cursor_frame = _audio_base_frame;
    _audio_decoded_end_us = static_cast<int64_t>(clamped * 1e6);
    _audio_last_pkt_pts_us = -1;
    _audio_packets_decoded = 0;
}

size_t MediaElementPlayer::step_audio_sync(size_t target_ahead_frames, int64_t max_ms) {
    harvest_audio_worker();
    const std::vector<uint8_t>& abuf = active_audio_buf();
    if (abuf.empty()) return 0;

    // If a background worker currently owns _audio_pipe, don't duplicate decode synchronously unless needed.
#ifndef BRWSR_KRNL
    if (_audio_async) {
        std::lock_guard<std::mutex> lk(_audio_async->mu);
        // A worker can finish between harvest and this lock. Its pending
        // result still owns the decoder and must be consumed before reuse.
        if (_audio_async->in_flight || _audio_async->has_result) return 0;
    }
#endif

    const size_t end_frame = _audio_base_frame + buffered_audio_frames();
    const size_t buffered_ahead = (end_frame > _audio_cursor_frame) ? (end_frame - _audio_cursor_frame) : 0;
    if (buffered_ahead >= target_ahead_frames) return 0;
    if (_audio_eof && !_audio_buf_dirty) return 0;

    bool reopened = false;
    const bool pipe_fresh = _audio_pipe && !_audio_buf_dirty &&
                            _audio_pipe_data == abuf.data() && _audio_pipe_size == abuf.size();
    if (!pipe_fresh) {
        const int64_t resume_us = _audio_decoded_end_us;
        if (!open_audio_pipe_locked(_audio_pipe, abuf, resume_us)) {
            _audio_pipe.reset();
            _audio_pipe_data = nullptr;
            _audio_pipe_size = 0;
            _audio_buf_dirty = false;
            _audio_eof = true;
            return 0;
        }
        _audio_pipe_data = abuf.data();
        _audio_pipe_size = abuf.size();
        _audio_buf_dirty = false;
        _audio_eof = false;
        _audio_has_track = true;
        reopened = true;
    }

    const size_t need_frames = target_ahead_frames - buffered_ahead;
    AudioStepResult res;
    step_audio_pipeline(*_audio_pipe, _audio_rate, _audio_ch, need_frames, max_ms,
                        _audio_decoded_end_us,
                        reopened ? _audio_last_pkt_pts_us : -1,
                        reopened && (_audio_decoded_end_us > 0 || _audio_last_pkt_pts_us >= 0),
                        reopened ? _audio_packets_decoded : 0u,
                        res);

    if (!res.pcm.empty()) {
        for (float s : res.pcm) _audio_pcm.push_back(s);
        _audio_decoded_end_us = std::max(_audio_decoded_end_us, res.end_us);
        if (res.last_pkt_pts_us >= 0) _audio_last_pkt_pts_us = res.last_pkt_pts_us;
        _audio_packets_decoded += res.packets;
        const size_t new_end = _audio_base_frame + buffered_audio_frames();
        if (new_end > _audio_decoded_total_frames) _audio_decoded_total_frames = new_end;
        if (res.max_duration > duration) duration = res.max_duration;
    }
    if (res.eof) {
        _audio_eof = true;
        double adur = static_cast<double>(_audio_base_frame + buffered_audio_frames()) /
                      static_cast<double>(std::max<uint32_t>(1u, _audio_rate));
        if (adur > duration) duration = adur;
    }
    return res.frames;
}

void MediaElementPlayer::kick_audio_prefetch_if_needed() {
    harvest_audio_worker();
    const std::vector<uint8_t>& abuf = active_audio_buf();
    if (abuf.empty() || !_audio_async) return;
    if (_audio_eof && !_audio_buf_dirty) return;

    const auto pol = audio_window_policy(_audio_rate);
    const size_t end_frame = _audio_base_frame + buffered_audio_frames();
    const size_t ahead = (end_frame > _audio_cursor_frame) ? (end_frame - _audio_cursor_frame) : 0;
    if (ahead >= pol.low_water_frames) return;

    uint64_t gen = 0;
#ifndef BRWSR_KRNL
    {
        std::lock_guard<std::mutex> lk(_audio_async->mu);
        // A worker can finish between harvest and this lock. Its pending
        // result still owns the decoder and must be consumed before reuse.
        if (_audio_async->in_flight || _audio_async->has_result) return;
        gen = _audio_async->generation;
    }
#else
    gen = _audio_async->generation;
#endif

    // Ensure _audio_pipe is open on the current buffer before handing ownership to the worker.
    bool reopened = false;
    const bool pipe_fresh = _audio_pipe && !_audio_buf_dirty &&
                            _audio_pipe_data == abuf.data() && _audio_pipe_size == abuf.size();
    if (!pipe_fresh) {
        if (!open_audio_pipe_locked(_audio_pipe, abuf, _audio_decoded_end_us)) {
            _audio_pipe.reset();
            _audio_pipe_data = nullptr;
            _audio_pipe_size = 0;
            _audio_buf_dirty = false;
            _audio_eof = true;
            return;
        }
        _audio_pipe_data = abuf.data();
        _audio_pipe_size = abuf.size();
        _audio_buf_dirty = false;
        _audio_eof = false;
        _audio_has_track = true;
        reopened = true;
    }

    const size_t want_frames = std::min(pol.bg_chunk_frames,
                                        (pol.target_ahead_frames > ahead) ? (pol.target_ahead_frames - ahead) : pol.bg_chunk_frames);
    const uint32_t rate = _audio_rate;
    const uint32_t ch = _audio_ch;
    const int64_t resume_us = _audio_decoded_end_us;
    const int64_t last_pts = reopened ? _audio_last_pkt_pts_us : -1;
    const bool trim_ov = reopened && (resume_us > 0 || last_pts >= 0);
    const size_t skip_nop = reopened ? _audio_packets_decoded : 0u;
    std::shared_ptr<AsyncAudioState> state = _audio_async;

#ifndef BRWSR_KRNL
    {
        std::lock_guard<std::mutex> lk(state->mu);
        state->in_flight = true;
        state->pipe = std::move(_audio_pipe);
    }
#else
    state->in_flight = true;
    state->pipe = std::move(_audio_pipe);
#endif

    global_thread_pool().submit([state, gen, rate, ch, want_frames, resume_us, last_pts, trim_ov, skip_nop]() {
        AudioStepResult res;
        if (state->pipe) {
            step_audio_pipeline(*state->pipe, rate, ch, want_frames, kAsyncAudioChunkMs,
                                resume_us, last_pts, trim_ov, skip_nop, res);
        } else {
            res.eof = true;
        }
#ifndef BRWSR_KRNL
        {
            std::lock_guard<std::mutex> lk(state->mu);
            state->result = std::move(res);
            state->result_gen = gen;
            state->has_result = true;
            state->in_flight = false;
        }
        state->cv.notify_all();
#else
        state->result = std::move(res);
        state->result_gen = gen;
        state->has_result = true;
        state->in_flight = false;
#endif
    });

#ifdef BRWSR_KRNL
    harvest_audio_worker();
#endif
}

void MediaElementPlayer::wait_video_worker() {
    if (!_video_async) return;
#ifndef BRWSR_KRNL
    std::unique_lock<std::mutex> lk(_video_async->mu);
    ++_video_async->generation;
    _video_async->cv.wait(lk, [&]() { return !_video_async->in_flight; });
    if (_video_async->pipe) {
        // Discard worker pipe since any in-flight frames from the old generation are dropped.
        _video_async->pipe.reset();
        _video_pipe_data = nullptr;
        _video_pipe_size = 0;
        _video_buf_dirty = true;
    }
    _video_async->has_result = false;
    _video_async->result = AsyncVideoState::StepResult{};
#else
    ++_video_async->generation;
    if (_video_async->pipe) {
        _video_async->pipe.reset();
        _video_pipe_data = nullptr;
        _video_pipe_size = 0;
        _video_buf_dirty = true;
    }
    _video_async->has_result = false;
    _video_async->result = AsyncVideoState::StepResult{};
#endif
}

void MediaElementPlayer::harvest_video_worker() {
    if (!_video_async) return;
    AsyncVideoState::StepResult harvested;
    bool got = false;
#ifndef BRWSR_KRNL
    {
        std::lock_guard<std::mutex> lk(_video_async->mu);
        if (_video_async->in_flight || !_video_async->has_result) return;
        if (_video_async->result_gen == _video_async->generation) {
            harvested = std::move(_video_async->result);
            if (!harvested.eof && _video_async->pipe) {
                _video_pipe = std::move(_video_async->pipe);
            } else {
                _video_async->pipe.reset();
            }
            got = true;
        } else {
            _video_async->pipe.reset();
        }
        _video_async->has_result = false;
        _video_async->result = AsyncVideoState::StepResult{};
    }
#else
    if (!_video_async->has_result) return;
    if (_video_async->result_gen == _video_async->generation) {
        harvested = std::move(_video_async->result);
        if (!harvested.eof && _video_async->pipe) {
            _video_pipe = std::move(_video_async->pipe);
        } else {
            _video_async->pipe.reset();
        }
        got = true;
    } else {
        _video_async->pipe.reset();
    }
    _video_async->has_result = false;
    _video_async->result = AsyncVideoState::StepResult{};
#endif
    if (!got) return;
    if (!harvested.frames.empty()) {
        if (_video_frames.empty()) {
            _video_frames = std::move(harvested.frames);
            _video_window_bytes = harvested.total_bytes;
        } else {
            for (auto& dv : harvested.frames) {
                if (dv.pts_sec <= _video_frames.back().pts_sec + 1e-4) continue;
                _video_window_bytes += dv.byte_size;
                _video_frames.push_back(std::move(dv));
            }
        }
        if (video_width == 0 && harvested.video_width > 0) {
            video_width = harvested.video_width;
            video_height = harvested.video_height;
        }
        if (harvested.max_duration > duration) duration = harvested.max_duration;
    }
    if (harvested.eof) {
        _video_eof = _video_pipe_size == active_video_buf().size();
        std::vector<uint8_t>().swap(_video_async->retained_input);
        _video_pipe.reset();
        _video_pipe_data = nullptr;
        _video_pipe_size = 0;
    }
}

const std::vector<uint8_t>& MediaElementPlayer::active_video_buf() const {
    return !_video_raw.empty() ? _video_raw : _raw;
}

size_t MediaElementPlayer::buffered_video_frames_ahead(double time_sec) const {
    size_t ahead = 0;
    for (const auto& dv : _video_frames) {
        if (dv.pts_sec > time_sec + 1e-4) ++ahead;
    }
    return ahead;
}

void MediaElementPlayer::reset_video_window() {
    wait_video_worker();
    _video_frames.clear();
    std::vector<uint8_t>().swap(_video_async->retained_input);
    _video_async->resume_at = 0.0;
    _video_window_bytes = 0;
    _video_pipe.reset();
    _video_pipe_data = nullptr;
    _video_pipe_size = 0;
    _video_eof = false;
    _video_buf_dirty = true;
    _last_presented_pts = -1.0;
}

void MediaElementPlayer::clear() {
    video_quality = {};
    error_sent = false;
    stop_live_stream();
    wait_audio_worker();
    wait_video_worker();
    _raw.clear();
    _audio_raw.clear();
    _video_raw.clear();
    _audio_pcm.clear();
    _audio_gain_scratch.clear();
    _audio_base_frame = 0;
    _audio_cursor_frame = 0;
    _audio_queued_until = 0;
    _audio_decoded_total_frames = 0;
    _audio_decoded_end_us = 0;
    _audio_last_pkt_pts_us = -1;
    _audio_packets_decoded = 0;
    _audio_pipe.reset();
    _audio_pipe_data = nullptr;
    _audio_pipe_size = 0;
    _audio_eof = false;
    _audio_buf_dirty = false;
    _audio_has_track = false;
    _video_frames.clear();
    std::vector<uint8_t>().swap(_video_async->retained_input);
    _video_async->resume_at = 0.0;
    _video_window_bytes = 0;
    _last_presented_pts = -1.0;
    _timeupdate_accum = 0.0;
    _video_pipe.reset();
    _video_pipe_data = nullptr;
    _video_pipe_size = 0;
    _video_eof = false;
    _video_buf_dirty = false;
    _mse_mode = false;
    _mse_eos = false;
    _audio_buffered.clear();
    _video_buffered.clear();
    _muxed_buffered.clear();
    _mse_raw_audio.reset();
    current_time = 0.0;
    duration = 0.0;
    ready_state = 0;
    network_state = 0;
    video_width = 0;
    video_height = 0;
    ended = false;
}

bool MediaElementPlayer::load_bytes(const uint8_t* data, size_t len, Node* target_node) {
    clear();
    if (!data || len == 0) return false;
    _raw.assign(data, data + len);
    return decode_loaded(target_node);
}

bool MediaElementPlayer::probe_metadata(const std::vector<uint8_t>& buf, bool want_video) {
    if (buf.empty()) return false;
    media::MediaPipeline pipe;
    if (!pipe.open(buf.data(), buf.size())) return false;
    double d = static_cast<double>(pipe.duration_us()) * 1e-6;
    if (d > duration) duration = d;
    if (pipe.has_audio_decoder()) _audio_has_track = true;
    const bool has_video = plays_video(pipe);
    if (want_video && has_video) {
        if (const auto* vs = pipe.video_stream()) {
            if (vs->width > 0) video_width = vs->width;
            if (vs->height > 0) video_height = vs->height;
        }
    }
    return has_video || pipe.has_audio_decoder();
}

// Movie and Segment headers can describe hours of media before the first
// fragment arrives. Only complete packets contribute to SourceBuffer.buffered.
static bool update_packet_ranges(const std::vector<uint8_t>& bytes, media::MediaType type,
                                 std::vector<TimeRange>& ranges) {
    const auto container = media::detect_container(bytes.data(), bytes.size());
    if (container != media::ContainerId::Webm && container != media::ContainerId::Mp4 &&
        container != media::ContainerId::Wav) return false;
    auto demux = media::open_demuxer(bytes.data(), bytes.size());
    if (!demux) return true;
    const int stream = demux->find_stream(type);
    if (stream < 0) return true;

    // Seek back slightly to recover the frame cadence for WebM SimpleBlocks
    // without copying the entire packet payload on each append.
    const double prior_end = ranges.empty() ? 0.0 : ranges.back().end;
    if (prior_end > 0.25) demux->seek_us(static_cast<int64_t>((prior_end - 0.25) * 1e6));
    double previous = -1.0;
    double cadence = type == media::MediaType::Video ? 1.0 / 30.0 : 0.020;
    media::Packet packet;
    while (demux->read_packet(packet)) {
        if (packet.stream_index != static_cast<uint32_t>(stream) || packet.pts_us == media::kNoPts) continue;
        const double start = packet.pts_us * 1e-6;
        if (previous >= 0 && start > previous && start - previous < 0.2) cadence = start - previous;
        previous = start;
        const double end = start + (packet.duration_us > 0 ? packet.duration_us * 1e-6 : cadence);
        if (end > prior_end) MseRegistry::merge_range(ranges, std::max(start, prior_end), end);
    }
    return true;
}

bool MediaElementPlayer::append_bytes(const uint8_t* data, size_t len, Node* target_node, std::string_view mime_hint) {
    if (!data || len == 0) return false;
    _mse_mode = true;
    const bool is_audio_mime = (mime_hint.find("audio/") != std::string_view::npos);
    const bool is_video_mime = (mime_hint.find("video/") != std::string_view::npos);
    const double saved_t = current_time;
    const auto apol = audio_window_policy(_audio_rate);
    const auto vprof = active_memory_profile();
    const size_t init_vframes = std::max<size_t>(2u, vprof.video_window_frames);
    bool ok = false;
    bool decoded_media = false;

    auto decode_raw_audio_fallback = [&]() -> bool {
        if (!_mse_raw_audio) _mse_raw_audio = std::make_unique<MseRawAudioState>();
        if (!_mse_raw_audio->initialized) {
            _mse_raw_audio->decoder.reset(mime_hint);
            _mse_raw_audio->initialized = true;
        }
        std::vector<float> pcm;
        const size_t prev_frames = _audio_decoded_total_frames;
        const size_t got_frames = _mse_raw_audio->decoder.push(data, len, mime_hint, pcm);
        if (got_frames > 0 && !pcm.empty()) {
            for (float s : pcm) _audio_pcm.push_back(s);
            _audio_decoded_total_frames += got_frames;
            _audio_decoded_end_us = static_cast<int64_t>(
                static_cast<double>(_audio_decoded_total_frames) * 1.0e6 / static_cast<double>(std::max<uint32_t>(1u, _audio_rate)));
            _audio_has_track = true;
            const double start_s = static_cast<double>(prev_frames) / static_cast<double>(std::max<uint32_t>(1u, _audio_rate));
            const double end_s = static_cast<double>(_audio_decoded_total_frames) / static_cast<double>(std::max<uint32_t>(1u, _audio_rate));
            if (end_s > duration) duration = end_s;
            MseRegistry::merge_range(is_audio_mime && !is_video_mime ? _audio_buffered : _muxed_buffered, start_s, end_s);
            decoded_media = true;
            return true;
        }
        return false;
    };

    if (is_audio_mime && !is_video_mime) {
        // Synchronize with any in-flight background audio worker before mutating _audio_raw,
        // WITHOUT clearing _audio_pcm or re-decoding from byte 0!
        wait_audio_worker();
        harvest_audio_worker();
        const double prev_end = _audio_buffered.empty() ? 0.0 : _audio_buffered.back().end;
        const size_t prev_decoded = _audio_decoded_total_frames;
        append_media_bytes_smart(_audio_raw, data, len);
        _audio_pipe.reset();
        _audio_pipe_data = nullptr;
        _audio_pipe_size = 0;
        _audio_buf_dirty = true;
        _audio_eof = false;

        const size_t end_frame = _audio_base_frame + buffered_audio_frames();
        const size_t ahead = (end_frame > _audio_cursor_frame) ? (end_frame - _audio_cursor_frame) : 0;
        bool probed = false;
        size_t got = 0;
        if (ahead < apol.eager_frames) {
            got = step_audio_sync(apol.eager_frames, kEagerAudioDecodeMs);
        }
        probed = probe_metadata(_audio_raw, false);
        if (got > 0 || _audio_decoded_total_frames > prev_decoded || probed) {
            ok = true;
            if (!update_packet_ranges(_audio_raw, media::MediaType::Audio, _audio_buffered)) {
                const double end = static_cast<double>(_audio_decoded_total_frames) / std::max(1u, _audio_rate);
                MseRegistry::merge_range(_audio_buffered, prev_end, end);
            }
            decoded_media = !_audio_buffered.empty();
        } else if (decode_raw_audio_fallback()) {
            ok = true;
        } else {
            ok = (ready_state > 0);
        }
    } else if (is_video_mime && !is_audio_mime) {
        harvest_video_worker();
        const double prev_end = _video_buffered.empty() ? 0.0 : _video_buffered.back().end;
        const size_t prev_vframes = _video_frames.size();
        // Restarting VP9 on every append replays up to a whole keyframe
        // interval. Finish the current index first, even during a refill.
        const bool continuing = _video_pipe_data && !_video_frames.empty() && !_video_buf_dirty &&
                                media::detect_container(_video_raw.data(), _video_raw.size()) == media::ContainerId::Webm;
        if (!continuing) {
            wait_video_worker();
            _video_pipe.reset();
            _video_pipe_data = nullptr;
            _video_pipe_size = 0;
            _video_async->resume_at = 0.0;
        } else if (_video_pipe_data == _video_raw.data() && len > _video_raw.capacity() - _video_raw.size()) {
            auto& retained = _video_async->retained_input;
            retained = std::move(_video_raw);
            _video_raw.reserve(retained.size() + len);
            _video_raw.insert(_video_raw.end(), retained.begin(), retained.end());
        }
        if (continuing && _video_raw.size() == _video_pipe_size)
            _video_async->resume_at = prev_end;
        append_media_bytes_smart(_video_raw, data, len);
        _video_eof = false;
        if (_video_frames.empty()) {
            _video_buf_dirty = false;
            ok = decode_video_initial(_video_raw, init_vframes, kEagerAppendVideoMs);
        } else if (continuing) {
            ok = true;
        } else {
            _video_buf_dirty = true;
            ok = probe_metadata(_video_raw, true) || (ready_state > 0);
        }
        if (update_packet_ranges(_video_raw, media::MediaType::Video, _video_buffered)) {
            decoded_media = !_video_buffered.empty();
            if (decoded_media && _video_buffered.back().end > duration)
                duration = _video_buffered.back().end;
        } else if (_video_frames.size() > prev_vframes || duration > prev_end + 1.0e-6) {
            decoded_media = true;
            double new_end = duration;
            if (!_video_frames.empty()) new_end = std::max(new_end, _video_frames.back().pts_sec + 0.033);
            if (new_end > prev_end + 1.0e-6) {
                MseRegistry::merge_range(_video_buffered, prev_end, new_end);
            }
        }
    } else {
        wait_audio_worker();
        harvest_audio_worker();
        wait_video_worker();
        harvest_video_worker();
        const double prev_end = _muxed_buffered.empty() ? 0.0 : _muxed_buffered.back().end;
        const size_t prev_decoded = _audio_decoded_total_frames;
        const size_t prev_vframes = _video_frames.size();
        append_media_bytes_smart(_raw, data, len);
        _audio_pipe.reset();
        _audio_pipe_data = nullptr;
        _audio_pipe_size = 0;
        _audio_buf_dirty = true;
        _audio_eof = false;
        _video_pipe.reset();
        _video_pipe_data = nullptr;
        _video_pipe_size = 0;
        _video_eof = false;

        if (_video_frames.empty()) {
            _video_buf_dirty = false;
            ok |= decode_video_initial(_raw, init_vframes, kEagerAppendVideoMs);
        } else {
            _video_buf_dirty = true;
            ok |= probe_metadata(_raw, true);
        }
        const size_t end_frame = _audio_base_frame + buffered_audio_frames();
        const size_t ahead = (end_frame > _audio_cursor_frame) ? (end_frame - _audio_cursor_frame) : 0;
        if (ahead < apol.eager_frames) {
            if (step_audio_sync(apol.eager_frames, kEagerAudioDecodeMs) > 0) ok = true;
        }
        const auto track = video_width > 0 ? media::MediaType::Video : media::MediaType::Audio;
        if (update_packet_ranges(_raw, track, _muxed_buffered)) {
            decoded_media = !_muxed_buffered.empty();
        } else if (_video_frames.size() > prev_vframes || _audio_decoded_total_frames > prev_decoded || duration > prev_end + 1.0e-6) {
            decoded_media = true;
            double new_end = duration;
            if (_audio_decoded_total_frames > 0) {
                new_end = std::max(new_end, static_cast<double>(_audio_decoded_total_frames) /
                                                static_cast<double>(std::max<uint32_t>(1u, _audio_rate)));
            }
            if (!_video_frames.empty()) new_end = std::max(new_end, _video_frames.back().pts_sec + 0.033);
            if (new_end > prev_end + 1.0e-6) {
                MseRegistry::merge_range(_muxed_buffered, prev_end, new_end);
            }
        } else if (!ok && decode_raw_audio_fallback()) {
            ok = true;
        }
        ok = ok || (ready_state > 0);
    }

    if (!ok && ready_state == 0) {
        network_state = 3; // NETWORK_NO_SOURCE
        return false;
    }

    if (decoded_media || buffered_audio_frames() > 0 || !_video_frames.empty()) {
        ready_state = 4;   // HAVE_ENOUGH_DATA
    } else if (ready_state < 1) {
        ready_state = 1;   // HAVE_METADATA (e.g., fMP4 init segment moov before first moof)
    }
    network_state = _mse_eos ? 1 : 2; // NETWORK_IDLE at EOS, NETWORK_LOADING while streaming
    if (duration > 0.0) current_time = std::min(saved_t, duration);
    _audio_cursor_frame = static_cast<size_t>(current_time * static_cast<double>(_audio_rate));
    present_video_frame(current_time, target_node);
    sync_node_ui(target_node);
    return true;
}

bool MediaElementPlayer::remove_buffered_range(double start_sec, double end_sec, std::string_view mime_hint) {
    if (!std::isfinite(start_sec) || !std::isfinite(end_sec) || end_sec <= start_sec) return false;
    const bool is_audio_mime = (mime_hint.find("audio/") != std::string_view::npos);
    const bool is_video_mime = (mime_hint.find("video/") != std::string_view::npos);

    if (is_audio_mime && !is_video_mime) {
        MseRegistry::erase_range(_audio_buffered, start_sec, end_sec);
    } else if (is_video_mime && !is_audio_mime) {
        MseRegistry::erase_range(_video_buffered, start_sec, end_sec);
    } else {
        MseRegistry::erase_range(_muxed_buffered, start_sec, end_sec);
        MseRegistry::erase_range(_audio_buffered, start_sec, end_sec);
        MseRegistry::erase_range(_video_buffered, start_sec, end_sec);
    }

    // Evict decoded video frames inside [start_sec, end_sec)
    if (!is_audio_mime || is_video_mime) {
        wait_video_worker();
        std::deque<DecodedVideo> kept;
        size_t kept_bytes = 0;
        for (auto& dv : _video_frames) {
            if (dv.pts_sec >= start_sec - 1.0e-4 && dv.pts_sec < end_sec + 1.0e-4) continue;
            kept_bytes += dv.byte_size;
            kept.push_back(std::move(dv));
        }
        _video_frames = std::move(kept);
        _video_window_bytes = kept_bytes;
    }

    // Evict or zero decoded audio PCM inside [start_sec, end_sec)
    if ((!is_video_mime || is_audio_mime) && _audio_ch > 0 && !_audio_pcm.empty()) {
        wait_audio_worker();
        const size_t sr = std::max<uint32_t>(1u, _audio_rate);
        const size_t r0 = static_cast<size_t>(std::max(0.0, start_sec) * static_cast<double>(sr));
        const size_t r1 = static_cast<size_t>(std::max(0.0, end_sec) * static_cast<double>(sr));
        const size_t b0 = _audio_base_frame;
        const size_t b1 = _audio_base_frame + buffered_audio_frames();
        if (r0 <= b0 && r1 >= b1) {
            _audio_pcm.clear();
            _audio_base_frame = r1;
            _audio_cursor_frame = std::max(_audio_cursor_frame, _audio_base_frame);
        } else if (r0 <= b0 && r1 > b0 && r1 < b1) {
            const size_t drop = r1 - b0;
            const size_t drop_s = std::min(_audio_pcm.size(), drop * _audio_ch);
            for (size_t i = 0; i < drop_s; ++i) _audio_pcm.pop_front();
            _audio_base_frame += drop;
            _audio_cursor_frame = std::max(_audio_cursor_frame, _audio_base_frame);
        } else if (r0 > b0 && r0 < b1 && r1 >= b1) {
            const size_t keep = r0 - b0;
            _audio_pcm.resize(keep * _audio_ch);
        } else if (r0 > b0 && r1 < b1) {
            const size_t s0 = (r0 - b0) * _audio_ch;
            const size_t s1 = std::min(_audio_pcm.size(), (r1 - b0) * _audio_ch);
            for (size_t i = s0; i < s1; ++i) _audio_pcm[i] = 0.0f;
        }
    }

    if (buffered_ranges().empty() && ready_state > 1) {
        ready_state = 1; // HAVE_METADATA
    }
    return true;
}

void MediaElementPlayer::set_mse_mode(bool on) {
    _mse_mode = on;
    if (on) {
        _mse_eos = false;
        network_state = 2; // NETWORK_LOADING
    }
}

void MediaElementPlayer::set_mse_duration(double dur_sec) {
    if (std::isfinite(dur_sec) && dur_sec >= 0.0) {
        duration = dur_sec;
    }
}

void MediaElementPlayer::mse_end_of_stream() {
    _mse_mode = true;
    _mse_eos = true;
    network_state = 1; // NETWORK_IDLE
    double max_end = 0.0;
    for (const auto& r : buffered_ranges()) {
        if (r.end > max_end) max_end = r.end;
    }
    if (!std::isfinite(duration) || duration <= 0.0) {
        duration = max_end;
    }
    if (ready_state >= 1 && max_end > 0.0) {
        ready_state = 4;
    }
}

std::vector<TimeRange> MediaElementPlayer::buffered_ranges(std::string_view mime_hint) const {
    if (_mse_mode) {
        const bool is_audio_mime = (mime_hint.find("audio/") != std::string_view::npos);
        const bool is_video_mime = (mime_hint.find("video/") != std::string_view::npos);
        if (is_audio_mime && !is_video_mime) return _audio_buffered;
        if (is_video_mime && !is_audio_mime) return _video_buffered;
        if (!mime_hint.empty() && !_muxed_buffered.empty()) return _muxed_buffered;
        if (_audio_raw.empty() && _video_raw.empty()) return _muxed_buffered;
        if (_audio_raw.empty()) return _video_buffered;
        if (_video_raw.empty()) return _audio_buffered;
        // The element can only play where both active SourceBuffers have data.
        std::vector<TimeRange> out;
        size_t a = 0, v = 0;
        while (a < _audio_buffered.size() && v < _video_buffered.size()) {
            const auto& audio = _audio_buffered[a];
            const auto& video = _video_buffered[v];
            MseRegistry::merge_range(out, std::max(audio.start, video.start), std::min(audio.end, video.end));
            if (audio.end < video.end) ++a;
            else ++v;
        }
        return out;
    }
    if (ready_state > 0 && std::isfinite(duration) && duration > 0.0) {
        return {TimeRange{0.0, duration}};
    }
    return {};
}

void MediaElementPlayer::evict_old_video_frames(double keep_time) {
    if (_video_frames.size() <= 1u) return;
    size_t best = 0;
    for (size_t i = 0; i < _video_frames.size(); ++i) {
        if (_video_frames[i].pts_sec <= keep_time + 1e-4) best = i;
        else break;
    }
    while (best > 0 && _video_frames.size() > 1u) {
        if (!_video_async->seeking) {
            const auto& frame = _video_frames.front();
            if (!frame.presented) ++video_quality.dropped;
            note_video_presentation(frame.codec, frame.w, frame.h,
                                    _video_frames[1].pts_sec - frame.pts_sec, !frame.presented);
        }
        const size_t sz = _video_frames.front().byte_size;
        _video_window_bytes = (_video_window_bytes >= sz) ? (_video_window_bytes - sz) : 0u;
        _video_frames.pop_front();
        --best;
    }
}

bool MediaElementPlayer::decode_video_initial(const std::vector<uint8_t>& buf,
                                              size_t max_video_frames, int64_t max_video_ms) {
    if (buf.empty()) return false;
    auto pipe = std::make_unique<media::MediaPipeline>();
    if (!pipe->open(buf.data(), buf.size())) return false;

    double d = static_cast<double>(pipe->duration_us()) * 1e-6;
    if (d > duration) duration = d;
    if (pipe->has_audio_decoder()) _audio_has_track = true;
    const bool has_video = plays_video(*pipe);
    if (!has_video && !pipe->has_audio_decoder()) return false;

    if (const auto* vs = has_video ? pipe->video_stream() : nullptr) {
        if (vs->width > 0) video_width = vs->width;
        if (vs->height > 0) video_height = vs->height;
    }

    bool decoded_any = false;
    const auto prof = active_memory_profile();
    const size_t win_frames = std::max<size_t>(2u, prof.video_window_frames);
    const size_t win_bytes  = std::max<size_t>(2u * 1024u * 1024u, prof.video_window_bytes);
    const size_t cap_frames = std::min(max_video_frames, win_frames);

    if (has_video && cap_frames > 0) {
        pipe->seek_us(0);
        const int64_t t0 = mono_ms();
        size_t decoded_here = 0;
        bool hit_eof = false;
        media::VideoFrame vf;
        bool got_v = false;
        while (_video_frames.size() < win_frames && decoded_here < cap_frames) {
            if (!_video_frames.empty() && _video_window_bytes >= win_bytes) break;
            if (decoded_here >= 1 && max_video_ms > 0 && (mono_ms() - t0) >= max_video_ms) break;
            const double start = mono_seconds();
            if (!pipe->step(nullptr, nullptr, &vf, &got_v)) {
                hit_eof = true;
                break;
            }
            if (!got_v || !vf.valid()) continue;
            const double decode_seconds = mono_seconds() - start;

            const size_t fbytes = vf.rgba.size();
            auto img = std::make_shared<Image>();
            img->width = static_cast<int>(vf.width);
            img->height = static_cast<int>(vf.height);
            img->rgba = std::move(vf.rgba);

            DecodedVideo dv;
            if (const auto* vs = pipe->video_stream()) {
                dv.codec = vs->codec;
                note_video_decode(dv.codec, vf.width, vf.height, decode_seconds);
            }
            dv.decode_seconds = decode_seconds;
            dv.pts_sec = (vf.pts_us != media::kNoPts) ? (static_cast<double>(vf.pts_us) * 1e-6)
                                                      : (static_cast<double>(_video_frames.size()) / 30.0);
            dv.w = vf.width;
            dv.h = vf.height;
            dv.byte_size = fbytes;
            dv.image = std::move(img);

            if (video_width == 0) { video_width = dv.w; video_height = dv.h; }
            double end_t = dv.pts_sec + std::max(0.033, static_cast<double>(vf.duration_us) * 1e-6);
            if (end_t > duration) duration = end_t;
            _video_window_bytes += dv.byte_size;
            _video_frames.push_back(std::move(dv));
            ++decoded_here;
            decoded_any = true;
        }
        _video_eof = hit_eof;
        if (!hit_eof) {
            _video_pipe = std::move(pipe);
            _video_pipe_data = buf.data();
            _video_pipe_size = buf.size();
        } else {
            _video_pipe.reset();
            _video_pipe_data = nullptr;
            _video_pipe_size = 0;
        }
    }
    return decoded_any || (pipe ? pipe->is_open() : true);
}

void MediaElementPlayer::decode_more_video_if_needed(double target_time, size_t max_new_frames, int64_t max_ms) {
    harvest_video_worker();
    const std::vector<uint8_t>& vbuf = active_video_buf();
    if (vbuf.empty() || max_new_frames == 0) return;

#ifndef BRWSR_KRNL
    if (_video_async) {
        std::lock_guard<std::mutex> lk(_video_async->mu);
        // A worker can finish between harvest and this lock. Its pending
        // result still owns the decoder and must be consumed before reuse.
        if (_video_async->in_flight || _video_async->has_result) return;
    }
#endif

    evict_old_video_frames(target_time);

    const auto prof = active_memory_profile();
    const size_t win_frames = std::max<size_t>(2u, prof.video_window_frames);
    const size_t win_bytes  = std::max<size_t>(2u * 1024u * 1024u, prof.video_window_bytes);

    if (_video_frames.size() >= win_frames) return;
    if (!_video_frames.empty() && _video_window_bytes >= win_bytes) return;

    const bool need_more = _video_frames.empty() || (target_time + 0.25 > _video_frames.back().pts_sec);
    if (!need_more) return;
    if (_video_eof && !_video_buf_dirty) return;

    const bool pipe_fresh = _video_pipe && !_video_buf_dirty &&
                            _video_pipe_data == vbuf.data() && _video_pipe_size == vbuf.size();
    if (!pipe_fresh) {
        _video_pipe = std::make_unique<media::MediaPipeline>();
        if (!_video_pipe->open(vbuf.data(), vbuf.size()) || !plays_video(*_video_pipe)) {
            _video_pipe.reset();
            _video_pipe_data = nullptr;
            _video_pipe_size = 0;
            _video_eof = true;
            _video_buf_dirty = false;
            return;
        }
        _video_pipe_data = vbuf.data();
        _video_pipe_size = vbuf.size();
        _video_buf_dirty = false;
        _video_eof = false;
        double d = static_cast<double>(_video_pipe->duration_us()) * 1e-6;
        if (d > duration) duration = d;

        double seek_t = 0.0;
        if (!_video_frames.empty()) {
            seek_t = (target_time > _video_frames.back().pts_sec + 1.0)
                ? target_time
                : _video_frames.back().pts_sec;
        } else {
            seek_t = target_time;
        }
        _video_pipe->seek_us(static_cast<int64_t>(std::max(0.0, seek_t) * 1e6));
    }

    const size_t want_frames = std::min(max_new_frames, win_frames - _video_frames.size());
    const size_t rem_bytes = (win_bytes > _video_window_bytes) ? (win_bytes - _video_window_bytes) : 0u;
    const double last_pts = _video_frames.empty() ? -1.0 : _video_frames.back().pts_sec;

    AsyncVideoState::StepResult res;
    AsyncVideoState::step_pipeline(*_video_pipe, last_pts, want_frames, rem_bytes,
                                   _video_frames.empty(), max_ms, res);
    if (!res.frames.empty()) {
        if (_video_frames.empty()) {
            _video_frames = std::move(res.frames);
            _video_window_bytes = res.total_bytes;
        } else {
            for (auto& dv : res.frames) {
                if (dv.pts_sec <= _video_frames.back().pts_sec + 1e-4) continue;
                _video_window_bytes += dv.byte_size;
                _video_frames.push_back(std::move(dv));
            }
        }
        if (video_width == 0 && res.video_width > 0) {
            video_width = res.video_width;
            video_height = res.video_height;
        }
        if (res.max_duration > duration) duration = res.max_duration;
    }
    if (res.eof) {
        _video_eof = true;
        _video_pipe.reset();
        _video_pipe_data = nullptr;
        _video_pipe_size = 0;
    }
}

void MediaElementPlayer::kick_video_prefetch_if_needed(double target_time) {
    harvest_video_worker();
    const std::vector<uint8_t>& vbuf = active_video_buf();
    if (vbuf.empty() || !_video_async) return;

    evict_old_video_frames(target_time);

    const auto prof = active_memory_profile();
    const size_t win_frames = std::max<size_t>(2u, prof.video_window_frames);
    const size_t win_bytes  = std::max<size_t>(2u * 1024u * 1024u, prof.video_window_bytes);
    const size_t low_water  = std::max<size_t>(1u, win_frames / 2u);

    if (_video_frames.size() >= win_frames) return;
    if (!_video_frames.empty() && _video_window_bytes >= win_bytes) return;
    if (_video_eof && !_video_buf_dirty) return;

    const size_t ahead = buffered_video_frames_ahead(target_time);
    const bool need_more = _video_frames.empty() ||
                           (ahead < low_water) ||
                           (target_time + 0.25 > _video_frames.back().pts_sec);
    if (!need_more) return;

    uint64_t gen = 0;
#ifndef BRWSR_KRNL
    {
        std::lock_guard<std::mutex> lk(_video_async->mu);
        // A worker can finish between harvest and this lock. Its pending
        // result still owns the decoder and must be consumed before reuse.
        if (_video_async->in_flight || _video_async->has_result) return;
        gen = _video_async->generation;
    }
#else
    gen = _video_async->generation;
#endif

    // Ensure _video_pipe is open on the current buffer before handing ownership to the worker.
    const bool pipe_fresh = _video_pipe && !_video_buf_dirty &&
                            (_video_pipe_data == vbuf.data() ||
                             _video_pipe_data == _video_async->retained_input.data());
    if (!pipe_fresh) {
        auto pipe = std::make_unique<media::MediaPipeline>();
        if (!pipe->open(vbuf.data(), vbuf.size()) || !plays_video(*pipe)) {
            _video_pipe.reset();
            _video_pipe_data = nullptr;
            _video_pipe_size = 0;
            _video_eof = true;
            _video_buf_dirty = false;
            return;
        }
        _video_pipe = std::move(pipe);
        _video_pipe_data = vbuf.data();
        _video_pipe_size = vbuf.size();
        _video_buf_dirty = false;
        _video_eof = false;
        double d = static_cast<double>(_video_pipe->duration_us()) * 1e-6;
        if (d > duration) duration = d;
        if (const auto* vs = _video_pipe->video_stream()) {
            if (vs->width > 0 && video_width == 0) video_width = vs->width;
            if (vs->height > 0 && video_height == 0) video_height = vs->height;
        }

        double seek_t = 0.0;
        if (!_video_frames.empty()) {
            seek_t = (target_time > _video_frames.back().pts_sec + 1.0)
                ? target_time
                : _video_frames.back().pts_sec;
        } else {
            seek_t = target_time;
        }
        // SimpleBlock timestamps are rounded to milliseconds. At an
        // aligned cluster boundary seek to the new keyframe, not the old one.
        if (_video_async->resume_at > 0.0 && std::abs(seek_t - _video_async->resume_at) < 0.1)
            seek_t = _video_async->resume_at + 0.002;
        _video_async->resume_at = 0.0;
        _video_pipe->seek_us(static_cast<int64_t>(std::max(0.0, seek_t) * 1e6));
    }

    const size_t want_frames = win_frames - _video_frames.size();
    const size_t rem_bytes = (win_bytes > _video_window_bytes) ? (win_bytes - _video_window_bytes) : 0u;
    const bool allow_first_over_budget = _video_frames.empty();
    const double last_pts = _video_frames.empty() ? -1.0 : _video_frames.back().pts_sec;
    std::shared_ptr<AsyncVideoState> state = _video_async;

#ifndef BRWSR_KRNL
    {
        std::lock_guard<std::mutex> lk(state->mu);
        state->in_flight = true;
        state->pipe = std::move(_video_pipe);
    }
#else
    state->in_flight = true;
    state->pipe = std::move(_video_pipe);
#endif

    global_thread_pool().submit([state, gen, last_pts, want_frames, rem_bytes, allow_first_over_budget]() {
        AsyncVideoState::StepResult res;
        if (state->pipe) {
            AsyncVideoState::step_pipeline(*state->pipe, last_pts, want_frames, rem_bytes,
                                           allow_first_over_budget, kAsyncVideoChunkMs, res);
        } else {
            res.eof = true;
        }
#ifndef BRWSR_KRNL
        {
            std::lock_guard<std::mutex> lk(state->mu);
            state->result = std::move(res);
            state->result_gen = gen;
            state->has_result = true;
            state->in_flight = false;
        }
        state->cv.notify_all();
#else
        state->result = std::move(res);
        state->result_gen = gen;
        state->has_result = true;
        state->in_flight = false;
#endif
    });

#ifdef BRWSR_KRNL
    harvest_video_worker();
#endif
}

bool MediaElementPlayer::decode_loaded(Node* target_node) {
    video_quality = {};
    wait_audio_worker();
    wait_video_worker();
    _audio_pcm.clear();
    _audio_base_frame = 0;
    _audio_cursor_frame = 0;
    _audio_queued_until = 0;
    _audio_decoded_total_frames = 0;
    _audio_decoded_end_us = 0;
    _audio_last_pkt_pts_us = -1;
    _audio_packets_decoded = 0;
    _audio_pipe.reset();
    _audio_pipe_data = nullptr;
    _audio_pipe_size = 0;
    _audio_eof = false;
    _audio_buf_dirty = true;
    _audio_has_track = false;

    current_time = 0.0;
    ended = false;
    _video_frames.clear();
    std::vector<uint8_t>().swap(_video_async->retained_input);
    _video_async->resume_at = 0.0;
    _video_window_bytes = 0;
    _video_pipe.reset();
    _video_pipe_data = nullptr;
    _video_pipe_size = 0;
    _video_eof = false;
    _video_buf_dirty = false;
    _last_presented_pts = -1.0;
    duration = 0.0;

    const auto prof = active_memory_profile();
    const size_t init_vframes = std::max<size_t>(2u, prof.video_window_frames);
    const auto apol = audio_window_policy(_audio_rate);

    bool ok = false;
    if (!_raw.empty()) {
        ok |= decode_video_initial(_raw, init_vframes, kEagerLoadVideoMs);
    }
    if (!_video_raw.empty()) {
        ok |= decode_video_initial(_video_raw, init_vframes, kEagerLoadVideoMs);
    }
    if (!active_audio_buf().empty()) {
        if (step_audio_sync(apol.eager_frames, kEagerAudioDecodeMs) > 0) ok = true;
        else if (probe_metadata(active_audio_buf(), false)) ok = true;
    }

    if (!ok) {
        network_state = 3; // NETWORK_NO_SOURCE
        return false;
    }

    ready_state = 4;   // HAVE_ENOUGH_DATA
    network_state = 1; // NETWORK_IDLE
    present_video_frame(current_time, target_node);
    sync_node_ui(target_node);
    return true;
}

bool MediaElementPlayer::play() {
    if (_live_mode) {
        harvest_live_stream();
        ended = false;
        paused = false;
        play_waiting = ready_state == 0;
        return true;
    }
    play_waiting = ready_state == 0;
    if (play_waiting) return false;
    if (ended) {
        current_time = 0.0;
        ended = false;
        reset_audio_stream(0.0);
        reset_video_window();
    }
    paused = false;
    kick_audio_prefetch_if_needed();
    kick_video_prefetch_if_needed(current_time);
    return true;
}

bool MediaElementPlayer::note_failed_source() {
    if (current_src.empty() || std::find(failed_sources.begin(), failed_sources.end(), current_src) != failed_sources.end()) return false;
    failed_sources.push_back(current_src);
    return true;
}

void MediaElementPlayer::pause() {
    play_waiting = false;
    paused = true;
}

void MediaElementPlayer::seek(double seconds, Node* target_node) {
    if (!std::isfinite(seconds)) return;
    if (_live_mode || !std::isfinite(duration)) {
        sync_node_ui(target_node);
        return;
    }
    wait_video_worker();
    _audio_queued_gain = -1.0f; // flush the old position on the next tick
    current_time = std::clamp(seconds, 0.0, std::max(0.0, duration));
    ended = (duration > 0.0 && current_time >= duration);

    const size_t target_frame = static_cast<size_t>(current_time * static_cast<double>(_audio_rate));
    const size_t buf_end = _audio_base_frame + buffered_audio_frames();
    if (target_frame < _audio_base_frame || target_frame > buf_end) {
        reset_audio_stream(current_time);
        const auto apol = audio_window_policy(_audio_rate);
        step_audio_sync(apol.eager_frames, kEagerAudioDecodeMs);
    } else {
        _audio_cursor_frame = target_frame;
        discard_consumed_audio();
    }

    // If seeking outside the currently cached video window, reset the sliding window to target_time.
    if (!_video_frames.empty() &&
        (current_time + 1e-4 < _video_frames.front().pts_sec ||
         current_time > _video_frames.back().pts_sec + 1.0)) {
        reset_video_window();
    }

    const size_t win_frames = std::max<size_t>(2u, active_memory_profile().video_window_frames);
    // Frames discarded while repositioning are not missed playback deadlines.
    _video_async->seeking = true;
    decode_more_video_if_needed(current_time, win_frames, kSeekDecodeVideoMs);
    present_video_frame(current_time, target_node);
    _video_async->seeking = false;
    sync_node_ui(target_node);
}

bool MediaElementPlayer::present_video_frame(double time_sec, Node* target_node) {
    if (!target_node || _video_frames.empty()) return false;
    evict_old_video_frames(time_sec);
    if (_video_frames.empty()) return false;

    size_t best = 0;
    for (size_t i = 0; i < _video_frames.size(); ++i) {
        if (_video_frames[i].pts_sec <= time_sec + 1e-4) best = i;
        else break;
    }
    auto& vf = _video_frames[best];
    if (!vf.image || !vf.image->valid()) return false;
    if (target_node->media_image == vf.image && std::fabs(_last_presented_pts - vf.pts_sec) < 1e-6) {
        return false;
    }

    // Zero-copy immutable Image pointer swap: when the old media_image refcount hits 0,
    // ~Image() automatically retires its GL texture handle via retire_gl_texture().
    target_node->media_image = vf.image;
    _last_presented_pts = vf.pts_sec;
    vf.presented = true;
    ++video_quality.presented;
    video_quality.width = vf.w;
    video_quality.height = vf.h;
    video_quality.pts = vf.pts_sec;
    video_quality.decode_seconds = vf.decode_seconds;
    video_quality.pending = true;
    return true;
}

void MediaElementPlayer::sync_node_ui(Node* target_node) const {
    if (!target_node) return;
    target_node->media_ui.has_controls = target_node->has_attr("controls");
    target_node->media_ui.playing = !paused && !ended;
    target_node->media_ui.muted = muted;
    target_node->media_ui.current_sec = static_cast<float>(current_time);
    target_node->media_ui.duration_sec = static_cast<float>(duration);
    if (!std::isfinite(duration)) {
        target_node->media_ui.progress = (!paused && ready_state >= 3) ? 1.0f : 0.0f;
    } else {
        target_node->media_ui.progress = (duration > 1e-4)
            ? std::clamp(static_cast<float>(current_time / duration), 0.0f, 1.0f)
            : 0.0f;
    }
}

void MediaElementPlayer::append_live_pcm_bounded(const float* samples, size_t sample_count) {
    if (!samples || sample_count == 0u || _audio_ch == 0u) return;
    const size_t max_samples = kLiveMaxPcmFrames * _audio_ch;
    if (sample_count >= max_samples) {
        // Keep only the most recent kLiveMaxPcmFrames
        const size_t drop_existing = _audio_pcm.size() / _audio_ch;
        const size_t drop_incoming = (sample_count - max_samples) / _audio_ch;
        _audio_pcm.clear();
        const size_t keep_off = sample_count - max_samples;
        for (size_t i = keep_off; i < sample_count; ++i) _audio_pcm.push_back(samples[i]);
        _audio_base_frame += drop_existing + drop_incoming;
        if (_audio_cursor_frame < _audio_base_frame) _audio_cursor_frame = _audio_base_frame;
        return;
    }
    const size_t new_total = _audio_pcm.size() + sample_count;
    if (new_total > max_samples) {
        const size_t excess_samples = new_total - max_samples;
        const size_t drop_frames = (excess_samples + _audio_ch - 1u) / _audio_ch;
        const size_t drop_samples = std::min(_audio_pcm.size(), drop_frames * _audio_ch);
        for (size_t i = 0; i < drop_samples; ++i) _audio_pcm.pop_front();
        _audio_base_frame += drop_samples / _audio_ch;
        if (_audio_cursor_frame < _audio_base_frame) _audio_cursor_frame = _audio_base_frame;
    }
    for (size_t i = 0; i < sample_count; ++i) _audio_pcm.push_back(samples[i]);
}

void MediaElementPlayer::harvest_live_stream() {
    if (!_live_mode || !_live) return;
    std::vector<float> batch;
    bool has_audio = false;
    bool eof = false;
#ifndef BRWSR_KRNL
    {
        std::lock_guard<std::mutex> lk(_live->mu);
        has_audio = _live->has_audio;
        eof = _live->eof;
        if (!_live->pending_pcm.empty()) {
            const size_t cur_frames = buffered_audio_frames();
            const size_t room_frames = (cur_frames < kLiveMaxPcmFrames)
                ? (kLiveMaxPcmFrames - cur_frames)
                : 0u;
            const size_t take_samples = std::min(_live->pending_pcm.size(), room_frames * _audio_ch);
            if (take_samples > 0u) {
                batch.resize(take_samples);
                for (size_t i = 0; i < take_samples; ++i) {
                    batch[i] = _live->pending_pcm.front();
                    _live->pending_pcm.pop_front();
                }
            }
        }
    }
    if (!batch.empty()) _live->cv.notify_all();
#else
    has_audio = _live->has_audio;
    eof = _live->eof;
#endif
    if (!batch.empty()) {
        append_live_pcm_bounded(batch.data(), batch.size());
        _audio_decoded_total_frames += batch.size() / _audio_ch;
    }
    if (has_audio || !batch.empty()) {
        _audio_has_track = true;
        ready_state = 4; // HAVE_ENOUGH_DATA
        network_state = eof ? 1 : 2;
        if (!std::isfinite(duration) || duration <= 0.0) {
            duration = std::numeric_limits<double>::infinity();
        }
    }
    if (eof) {
        _live_eof = true;
        network_state = ready_state > 0 ? 1 : 3; // NETWORK_IDLE, or NETWORK_NO_SOURCE: refused or nothing to play
    }
}

bool MediaElementPlayer::start_live_stream(const HttpClient& http_template, const Url& url,
                                           Node* target_node, std::string_view mime_hint,
                                           const RequestPolicy* policy) {
    if (!url.valid) return false;
    clear();
    _live_mode = true;
    _live_eof = false;
    _live_frame_frac = 0.0;
    _audio_rate = kLiveOutRate;
    _audio_ch = kLiveOutChannels;
    current_src = url.str();
    current_time = 0.0;
    duration = std::numeric_limits<double>::infinity();
    ready_state = 0;
    network_state = 2; // NETWORK_LOADING
    ended = false;

    _live = std::make_shared<LiveStreamState>();
    _live->decoder.reset(mime_hint);
    sync_node_ui(target_node);

#ifndef BRWSR_KRNL
    const std::string ua = http_template.user_agent();
    const bool h3 = http_template.h3_probe_enabled();
    const Url target_url = url;
    std::shared_ptr<LiveStreamState> state = _live;

    _live->reader_thread = std::thread([state, ua, h3, target_url, req_policy = policy ? *policy : RequestPolicy{}]() {
        HttpClient client;
        client.set_user_agent(ua);
        client.set_h3_probe_enabled(h3);

        HttpRequest req;
        req.url = target_url;
        req.method = "GET";
        req.policy = req_policy;
        req.headers.push_back({"Icy-MetaData", "0"});

        const CancelToken cancel = CancelToken::from(state->cancel_gen);
        std::vector<float> tmp_pcm;
        tmp_pcm.reserve(8192u);

        auto on_headers = [&](const HttpStreamHead& head) -> bool {
            if (state->cancel.load(std::memory_order_acquire)) return false;
            if (head.status < 200 || head.status >= 300) return false;
            std::lock_guard<std::mutex> lk(state->mu);
            if (!head.content_type.empty()) state->decoder.set_mime_hint(head.content_type);
            if (auto it = head.headers.find("icy-metaint"); it != head.headers.end() && !it->second.empty()) {
                size_t metaint = 0;
                for (char c : it->second) {
                    if (c >= '0' && c <= '9') metaint = metaint * 10u + static_cast<size_t>(c - '0');
                    else if (c != ' ' && c != '\t') break;
                }
                if (metaint > 0u && metaint <= 1024u * 1024u) {
                    state->decoder.set_icy_metaint(metaint);
                }
            }
            return true;
        };

        auto on_chunk = [&](const uint8_t* data, size_t len) -> bool {
            if (state->cancel.load(std::memory_order_acquire)) return false;
            // Backpressure: pause reading briefly when >4s of decoded PCM is already queued
            {
                std::unique_lock<std::mutex> lk(state->mu);
                while (!state->cancel.load(std::memory_order_acquire) &&
                       (state->pending_pcm.size() / kLiveOutChannels) >= kLiveBackpressureFrames) {
                    state->cv.wait_for(lk, std::chrono::milliseconds(20), [&]() {
                        return state->cancel.load(std::memory_order_acquire) ||
                               (state->pending_pcm.size() / kLiveOutChannels) <= kLiveResumeFrames;
                    });
                }
            }
            if (state->cancel.load(std::memory_order_acquire)) return false;

            tmp_pcm.clear();
            size_t produced_frames = 0;
            size_t in_bytes = 0;
            {
                std::lock_guard<std::mutex> lk(state->mu);
                produced_frames = state->decoder.push(data, len, {}, tmp_pcm);
                in_bytes = state->decoder.buffered_input_bytes();
                if (!tmp_pcm.empty()) {
                    const size_t max_samples = kLiveMaxPcmFrames * kLiveOutChannels;
                    if (state->pending_pcm.size() + tmp_pcm.size() > max_samples) {
                        const size_t excess = (state->pending_pcm.size() + tmp_pcm.size()) - max_samples;
                        const size_t drop = std::min(state->pending_pcm.size(),
                                                     ((excess + kLiveOutChannels - 1u) / kLiveOutChannels) * kLiveOutChannels);
                        for (size_t i = 0; i < drop; ++i) state->pending_pcm.pop_front();
                    }
                    const size_t start = (tmp_pcm.size() > max_samples) ? (tmp_pcm.size() - max_samples) : 0u;
                    for (size_t i = start; i < tmp_pcm.size(); ++i) state->pending_pcm.push_back(tmp_pcm[i]);
                    state->has_audio = true;
                }
            }
            if (produced_frames > 0u) {
                state->total_decoded_frames.fetch_add(produced_frames, std::memory_order_release);
            }
            state->input_buffered_bytes.store(in_bytes, std::memory_order_release);
            return !state->cancel.load(std::memory_order_acquire);
        };

        const HttpStreamResult sr = client.fetch_stream(req, on_headers, on_chunk, 8, cancel, 10000);
        {
            std::lock_guard<std::mutex> lk(state->mu);
            state->eof = true;
        }
        state->cv.notify_all();
    });
    return true;
#else
    (void)http_template;
    (void)policy;
    return false;
#endif
}

void MediaElementPlayer::stop_live_stream() {
    if (_live) {
#ifndef BRWSR_KRNL
        _live->cancel.store(true, std::memory_order_release);
        _live->cancel_gen.fetch_add(1u, std::memory_order_release);
        _live->cv.notify_all();
        if (_live->reader_thread.joinable()) {
            _live->reader_thread.join();
        }
#endif
        _live.reset();
    }
    _live_mode = false;
    _live_eof = false;
    _live_frame_frac = 0.0;
}

bool MediaElementPlayer::is_live_stream() const {
    return _live_mode;
}

bool MediaElementPlayer::push_live_chunk(const uint8_t* data, size_t len, std::string_view mime_hint) {
    if (!data || len == 0u) return false;
    if (!_live_mode) {
        wait_audio_worker();
        wait_video_worker();
        _raw.clear();
        _audio_raw.clear();
        _video_raw.clear();
        _audio_pipe.reset();
        _audio_pipe_data = nullptr;
        _audio_pipe_size = 0;
        _audio_eof = false;
        _audio_buf_dirty = false;
        _audio_rate = kLiveOutRate;
        _audio_ch = kLiveOutChannels;
        _live_mode = true;
        _live_eof = false;
        _live_frame_frac = 0.0;
        duration = std::numeric_limits<double>::infinity();
        network_state = 2; // NETWORK_LOADING
        ended = false;
    }
    if (!_live) {
        _live = std::make_shared<LiveStreamState>();
        _live->decoder.reset(mime_hint);
    }

    std::vector<float> decoded_pcm;
    size_t produced_frames = 0;
    size_t in_bytes = 0;
#ifndef BRWSR_KRNL
    {
        std::lock_guard<std::mutex> lk(_live->mu);
        produced_frames = _live->decoder.push(data, len, mime_hint, decoded_pcm);
        in_bytes = _live->decoder.buffered_input_bytes();
        if (produced_frames > 0u) _live->has_audio = true;
    }
    if (produced_frames > 0u) {
        _live->total_decoded_frames.fetch_add(produced_frames, std::memory_order_release);
    }
    _live->input_buffered_bytes.store(in_bytes, std::memory_order_release);
#else
    produced_frames = _live->decoder.push(data, len, mime_hint, decoded_pcm);
    in_bytes = _live->decoder.buffered_input_bytes();
    if (produced_frames > 0u) {
        _live->has_audio = true;
        _live->total_decoded_frames += produced_frames;
    }
    _live->input_buffered_bytes = in_bytes;
#endif

    if (!decoded_pcm.empty()) {
        append_live_pcm_bounded(decoded_pcm.data(), decoded_pcm.size());
        _audio_decoded_total_frames += produced_frames;
        _audio_has_track = true;
        ready_state = 4;   // HAVE_ENOUGH_DATA
        network_state = 2; // NETWORK_LOADING
        duration = std::numeric_limits<double>::infinity();
    }
    return true;
}

size_t MediaElementPlayer::live_input_buffered_bytes() const {
    if (!_live) return 0u;
#ifndef BRWSR_KRNL
    return _live->input_buffered_bytes.load(std::memory_order_acquire);
#else
    return _live->input_buffered_bytes;
#endif
}

bool MediaElementPlayer::tick(double dt_sec, PlatformAudio* audio_out, Node* target_node,
                              bool& out_timeupdate, bool& out_ended, bool exclusive_audio) {
    out_timeupdate = false;
    out_ended = false;

    if (_live_mode) {
        harvest_live_stream();
        if (paused || ready_state == 0) {
            sync_node_ui(target_node);
            return false;
        }
        const double step = std::max(0.0, dt_sec) * std::clamp(static_cast<double>(playback_rate), 0.25, 4.0);
        const double exact_frames = step * static_cast<double>(_audio_rate) + _live_frame_frac;
        const size_t want_frames = static_cast<size_t>(std::floor(exact_frames));
        _live_frame_frac = exact_frames - static_cast<double>(want_frames);

        const size_t avail = buffered_audio_frames();
        const size_t take = std::min(avail, want_frames);
        if (take > 0u) {
            const size_t sample_cnt = take * _audio_ch;
            if (audio_out && audio_out->is_open()) {
                const float gain = muted ? 0.0f : std::clamp(volume, 0.0f, 1.0f);
                _audio_gain_scratch.resize(sample_cnt);
                for (size_t i = 0; i < sample_cnt; ++i) {
                    _audio_gain_scratch[i] = _audio_pcm[i] * gain;
                }
                audio_out->queue_f32(_audio_gain_scratch.data(), _audio_gain_scratch.size());
            }
            for (size_t i = 0; i < sample_cnt && !_audio_pcm.empty(); ++i) _audio_pcm.pop_front();
            _audio_base_frame += take;
            _audio_cursor_frame = _audio_base_frame;
            const double played_sec = static_cast<double>(take) / static_cast<double>(std::max<uint32_t>(1u, _audio_rate));
            current_time += played_sec;
            _timeupdate_accum += played_sec;
        }

        if (_live_eof && buffered_audio_frames() == 0u) {
            paused = true;
            ended = true;
            out_ended = true;
            out_timeupdate = true;
        } else if (_timeupdate_accum >= 0.25) {
            _timeupdate_accum = 0.0;
            out_timeupdate = true;
        }

        sync_node_ui(target_node);
        return out_timeupdate || out_ended || (target_node && target_node->has_attr("controls"));
    }

    const bool output = audio_out && audio_out->is_open();
    const float gain = muted ? 0.0f : std::clamp(volume, 0.0f, 1.0f);
    const bool buffered_output = output && exclusive_audio && playback_rate == 1.0f && gain > 0.0f &&
                                 audio_out->sample_rate() == _audio_rate && audio_out->channels() == _audio_ch;
    if (_audio_queued_until && (paused || !buffered_output || gain != _audio_queued_gain)) {
        if (output) audio_out->clear();
        _audio_queued_until = 0;
    }
    if (paused || ready_state == 0) return false;

    harvest_audio_worker();
    harvest_video_worker();

    // The animation clock is capped at 50 ms. A long script or video decode
    // must not slow playback while the audio device keeps consuming samples.
    double step = std::max(0.0, dt_sec) * std::clamp(static_cast<double>(playback_rate), 0.25, 4.0);
    const size_t submitted = _audio_queued_until;
    size_t played = 0;
    if (buffered_output && submitted) {
        const size_t queued = audio_out->queued_bytes() / (sizeof(int16_t) * _audio_ch);
        played = submitted - std::min(queued, submitted);
        step = std::max(0.0, static_cast<double>(played) / _audio_rate - current_time);
        if (!queued) _audio_queued_until = 0;
    } else if (buffered_output && !_audio_pcm.empty() && _audio_base_frame <= _audio_cursor_frame) {
        step = 0.0; // first fill: nothing has played yet
    }
    current_time += step;
    _timeupdate_accum += step;

    // Ensure streaming audio buffer stays topped up without blocking the Engine Thread
    if (!active_audio_buf().empty()) {
        const auto apol = audio_window_policy(_audio_rate);
        const size_t buf_end = _audio_base_frame + buffered_audio_frames();
        const size_t ahead = (buf_end > _audio_cursor_frame) ? (buf_end - _audio_cursor_frame) : 0;
        if (ahead < apol.critical_frames && (!_audio_eof || _audio_buf_dirty)) {
            step_audio_sync(apol.critical_frames * 2u, kSyncAudioRescueMs);
        }
        kick_audio_prefetch_if_needed();
    }

    if (!_audio_pcm.empty()) {
        const size_t end = _audio_base_frame + buffered_audio_frames();
        const size_t clock = std::max(played, static_cast<size_t>(current_time * _audio_rate));
        const size_t consumed = std::min(end, clock);
        // Allow extra headroom for page scripts during MSE refills. Retain PCM
        // so a pause or volume change can refill from the audible position.
        // Even if the queue just drained, the last block was already sent.
        const size_t first = std::max({_audio_base_frame, _audio_cursor_frame, submitted});
        const size_t last = buffered_output ? std::min(end, clock + _audio_rate / (_mse_mode ? 4 : 8)) : consumed;
        if (output && gain > 0.0f && last > first) {
            const size_t offset = (first - _audio_base_frame) * _audio_ch;
            _audio_gain_scratch.resize((last - first) * _audio_ch);
            for (size_t i = 0; i < _audio_gain_scratch.size(); ++i)
                _audio_gain_scratch[i] = _audio_pcm[offset + i] * gain;
            audio_out->queue_f32(_audio_gain_scratch.data(), _audio_gain_scratch.size());
            if (buffered_output) {
                _audio_queued_until = last;
                _audio_queued_gain = gain;
            }
        }
        if (consumed > _audio_cursor_frame) {
            _audio_cursor_frame = consumed;
            discard_consumed_audio();
        }
    }

    if (duration > 0.0 && current_time >= duration) {
        if (_mse_mode && !_mse_eos) {
            // MSE stream still open: wait at buffered frontier until more segments or endOfStream()
            current_time = duration;
        } else if (loop) {
            current_time = std::fmod(current_time, duration);
            reset_audio_stream(current_time);
            const auto apol = audio_window_policy(_audio_rate);
            step_audio_sync(apol.eager_frames, kEagerAudioDecodeMs);
            reset_video_window();
        } else {
            current_time = duration;
            paused = true;
            ended = true;
            out_ended = true;
            out_timeupdate = true;
        }
    } else if (_timeupdate_accum >= 0.25) {
        _timeupdate_accum = 0.0;
        out_timeupdate = true;
    }

    // SDL consumes 1024 samples at once (~21 ms at 48 kHz). Interpolate
    // between device updates so 60 Hz video isn't capped at 47 Hz. Keep
    // audio accounting on the exact device clock and snap after stalls.
    double video_time = current_time;
    if (buffered_output && submitted && _audio_queued_until && !_video_frames.empty() && !ended) {
        const double predicted = _video_async->presentation_time + std::max(0.0, dt_sec);
        const double drift = current_time - predicted;
        if (std::abs(drift) < 0.025)
            video_time = std::max(_video_async->presentation_time, predicted + drift * 0.1);
    }
    _video_async->presentation_time = video_time;
    if (!active_video_buf().empty()) {
#ifdef BRWSR_KRNL
        const size_t win_frames = std::max<size_t>(2u, active_memory_profile().video_window_frames);
        decode_more_video_if_needed(video_time, win_frames, kTickDecodeVideoMs);
#else
        evict_old_video_frames(video_time);
        // Fast synchronous fallback only when no frame is buffered yet (initial poster / post-loop wrap)
        // or in deterministic headless mode (audio_out == nullptr) when playback outruns the window.
        if ((_video_frames.empty() ||
             (audio_out == nullptr && video_time > _video_frames.back().pts_sec + 0.5)) &&
            (!_video_eof || _video_buf_dirty)) {
            decode_more_video_if_needed(video_time, 1u, kTickDecodeVideoMs);
        }
        kick_video_prefetch_if_needed(video_time);
#endif
    }
    const bool video_changed = present_video_frame(video_time, target_node);
    sync_node_ui(target_node);
    return video_changed || out_timeupdate || out_ended || (target_node && target_node->has_attr("controls"));
}

size_t MediaElementPlayer::decoded_audio_frames() const {
    if (_live) {
#ifndef BRWSR_KRNL
        return std::max(_audio_decoded_total_frames,
                        _live->total_decoded_frames.load(std::memory_order_acquire));
#else
        return std::max(_audio_decoded_total_frames, _live->total_decoded_frames);
#endif
    }
    return _audio_decoded_total_frames;
}

size_t MediaElementPlayer::buffered_audio_frames() const {
    return _audio_ch ? (_audio_pcm.size() / _audio_ch) : 0;
}

size_t MediaElementPlayer::decoded_video_frames() const {
    return _video_frames.size();
}

} // namespace brwsr
