#include "driver/twai.h"
#include <WiFi.h>
#include <WebServer.h>
#include <Update.h>

#define CAN_TX 23
#define CAN_RX 22
const char* AP_SSID = "A-OBD";
const char* AP_PASS = "12345678";

// ---- Offline log (WROOM only): 1 Hz ring buffer, capped at 1 hour -------------
#define LOG_CAP          3600    // max UNACKNOWLEDGED samples on the ESP32 (3600 @ 1 Hz = 1 hour, ~70 KB)
#define LOG_INTERVAL_MS  1000    // sampling period
#define LOG_MAX_PER_REQ  300     // max samples per /log response

struct Telemetry {
  uint16_t soc;
  uint16_t soh;
  uint16_t deltaSoc;
  uint16_t voltage;
  uint16_t imbalance;
  int      balancing;
  int      rpm;
  int      driveMode;
  bool     sideStand;
  bool     frontBrake, rearBrake, highBeam, startSwitch;
  bool     killSwitch, storageSwitch, horn;
  bool     indicatorLeftSide, indicatorRightSide, indicatorCenterSide, keyOn;
  int      rangeKm;
  uint16_t cellV[14];
  uint8_t  cellSoh[14];
  uint32_t chargerOV;
  uint32_t chargerOI;
  uint32_t chargerIV;
  int16_t  motorI;
  int16_t  motorTemp;
  bool     displayFan;
  uint16_t chargerFan1, chargerFan2;
  bool     forcedEco, smartEco;
  bool     seatLock, chargerLock1, chargerLock2;
  bool     chargerConnected;
  int16_t  controllerTemp;
  int16_t  throttleOut, throttle1, throttle3;
  uint16_t humidity;
  int16_t  ambientTemp;
  uint16_t maxCellSoh, minCellSoh;
  uint16_t pduVoltage;
  int16_t  cellTemp[5];
  int16_t  afeDieTemp, packCurrent;
  int16_t  eftTemp, eciTemp, senseTemp;
  uint16_t deratedDsgI, deratedChgI, deratedRegenI, dsgLimTemp;
  uint16_t chgCellRule, chgCmdRateLtd;
  int16_t  chgPostQuant;
  uint16_t soe, socEkf, maxSoc, minSocEst;
  int16_t  minV1Est, minV2Est;
  uint16_t cellSoc[14];
  uint32_t odometer;
  uint8_t  bmsHwVer, bmsFw[3], bodyFw[3], gtwFw[3], motorFw[3];
  char     binId[16];
  uint64_t moduleUptime;
  int16_t  imuRoll, imuPitch, imuYaw;
  uint8_t  imuOrient;
  uint32_t faultBits;
  bool     faultsSeen;
  char     vin[18];
  char     scooterId[9];
  uint64_t bmsUptime;
  unsigned long lastDiagMs;
  int16_t  imuAccX, imuAccY, imuAccZ;
  uint8_t  navJoystick;
  uint8_t  parkAssistA, parkAssistB;
  uint16_t boardTempRefV, vref2, vref3, mosfetPwrV, afeVreg;
  uint8_t  chaMode, chaAckNack, chaNackReason, chaFWVer, chaDoCV, chaStopCharging;
  uint32_t chaUID;
  uint16_t chaIref;
  float    chgSocLimit;
  int16_t  motorMcuTemp;
  int32_t  mcRpm, tcRpm;
  bool     chaSeen, accSeen, parkSeen, bdiagSeen, bmsUpSeen, motorSeen;
};

Telemetry snap;
SemaphoreHandle_t mtx;
WebServer server(80);
volatile bool chartOn = false;
volatile uint16_t chartId = 0;
volatile unsigned long chartUntil = 0;

// ---- Offline log state (only touched from the Arduino loop task) -------------
struct LogSample {
  uint32_t t;          // device uptime, seconds
  uint16_t voltage;    // pack voltage, 0.01 V units (same as snap.voltage)
  uint16_t soc;        // state of charge, 0.01 % units (same as snap.soc)
  int16_t  motorTemp;  // deg C
  uint8_t  range;      // km
  uint8_t  mode;       // raw drive mode code
  int16_t  motorI;     // motor battery current, 0.1 A units (signed)
  uint16_t rpm;        // motor RPM
  uint32_t odo;        // odometer, metres (same as snap.odometer)
};
static LogSample logBuf[LOG_CAP];
static uint32_t logHead  = 0;   // sequence number of newest sample (0 = none yet)
static uint32_t logSent  = 0;   // highest sequence number transmitted to a browser
static uint32_t logAcked = 0;   // highest sequence number the browser confirmed (everything <= this is deleted)
static uint32_t logBootId = 0;  // random per boot so the browser can detect restarts
unsigned long lastLogSample = 0;

inline const char* driveModeName(int v){
  switch(v){
    case 1: return "SPORTS";
    case 2: return "DRIVE";
    case 3: return "ECO";
    case 6: return "WARP";
    case 8: return "S. ECO";
    default: return "UNKNOWN";
  }
}

const char htmlPage[] PROGMEM = "\n"
"<!DOCTYPE html>\n"
"<html lang=\"en\">\n"
"<head>\n"
"<meta charset=\"UTF-8\">\n"
"<meta name=\"viewport\" content=\"width=device-width,initial-scale=1,viewport-fit=cover\">\n"
"<title>A-OBD v6</title>\n"
"<style>\n"
":root{\n"
"  --bg:#eef0f2; --card:#ffffff; --sub:#f7f8fa; --text:#1e2329; --muted:#636c76;\n"
"  --line:#dfe3e7; --line2:#edf0f2; --acc:#3f6655; --acc-bg:#ebf1ee;\n"
"  --ok:#2d6a4f; --ok-bg:#e8f3ed; --warn:#9a6700; --warn-bg:#fdf4e3;\n"
"  --bad:#b4372d; --bad-bg:#fbeae8; --off:#8c959f; --off-bg:#f0f2f4;\n"
"}\n"
"*{box-sizing:border-box}\n"
"html{-webkit-text-size-adjust:100%}\n"
"body{\n"
"  margin:0; padding:0 0 28px; background:var(--bg); color:var(--text);\n"
"  font-family:-apple-system,BlinkMacSystemFont,\"Segoe UI\",Roboto,Helvetica,Arial,sans-serif;\n"
"  font-size:13px; line-height:1.4; -webkit-font-smoothing:antialiased;\n"
"}\n"
".mono{font-variant-numeric:tabular-nums;font-feature-settings:\"tnum\" 1}\n"
"\n"
"/* Header */\n"
"header{background:var(--card);border-bottom:1px solid var(--line);padding:12px 14px 10px}\n"
".hd-top{display:flex;align-items:center;justify-content:space-between;gap:10px;max-width:640px;margin:0 auto}\n"
".brand{display:flex;align-items:baseline;gap:8px}\n"
".brand h1{margin:0;font-size:17px;font-weight:800;letter-spacing:-.2px}\n"
".brand .ver{font-size:10px;font-weight:700;color:var(--acc);background:var(--acc-bg);border:1px solid #cddbd4;padding:2px 7px;border-radius:4px;letter-spacing:.4px}\n"
".hd-sub{font-size:10.5px;color:var(--muted);margin-top:2px}\n"
".hd-chips{display:flex;gap:6px;flex-wrap:wrap;max-width:640px;margin:9px auto 0}\n"
".chip{display:inline-flex;align-items:center;gap:5px;font-size:11px;font-weight:600;color:var(--muted);background:var(--sub);border:1px solid var(--line);border-radius:6px;padding:3px 8px}\n"
".chip b{color:var(--text);font-weight:700}\n"
".dot{width:7px;height:7px;border-radius:50%;background:var(--off);display:inline-block}\n"
".dot.ok{background:var(--ok)}\n"
".dot.bad{background:var(--bad)}\n"
"\n"
"/* Sticky Nav Tabs */\n"
".tabs{\n"
"  position:sticky;top:0;z-index:20;background:var(--card);border-bottom:1px solid var(--line);\n"
"  display:flex;overflow-x:auto;scrollbar-width:none;-webkit-overflow-scrolling:touch;padding:0 6px;\n"
"}\n"
".tabs::-webkit-scrollbar{display:none}\n"
".tabs-in{display:flex;gap:2px;max-width:640px;width:100%;margin:0 auto}\n"
".tab{\n"
"  flex:1 0 auto;border:0;background:none;color:var(--muted);\n"
"  font:700 11.5px/1 inherit;letter-spacing:.4px;text-transform:uppercase;\n"
"  padding:11px 10px 9px;border-bottom:2.5px solid transparent;cursor:pointer;white-space:nowrap;\n"
"}\n"
".tab.active{color:var(--acc);border-bottom-color:var(--acc);background:var(--sub)}\n"
"\n"
"/* Layout */\n"
".wrap{max-width:640px;margin:0 auto;padding:10px 10px 0}\n"
".panel{display:none}\n"
".panel.active{display:block}\n"
"\n"
"/* Hero KPIs */\n"
".hero{display:grid;grid-template-columns:1fr 1fr;gap:8px;margin-bottom:10px}\n"
".kpi{background:var(--card);border:1px solid var(--line);border-radius:10px;padding:11px 12px 10px}\n"
".kpi .lbl{font-size:10px;font-weight:700;letter-spacing:.7px;text-transform:uppercase;color:var(--muted);display:flex;justify-content:space-between;align-items:center}\n"
".kpi .val{font-size:25px;font-weight:800;letter-spacing:-.6px;line-height:1.15;margin-top:4px}\n"
".kpi .u{font-size:12px;font-weight:600;color:var(--muted);margin-left:2px}\n"
".kpi .sub{font-size:11px;color:var(--muted);margin-top:4px;font-weight:500}\n"
".bar{height:5px;border-radius:3px;background:#e6eaee;margin-top:7px;overflow:hidden}\n"
".bar i{display:block;height:100%;background:var(--acc);border-radius:3px;transition:width .25s ease}\n"
".bar i.warn{background:var(--warn)}\n"
".bar i.bad{background:var(--bad)}\n"
"\n"
"/* Cards */\n"
".card{background:var(--card);border:1px solid var(--line);border-radius:10px;overflow:hidden;margin-bottom:10px}\n"
".card-h{\n"
"  padding:8px 12px;background:var(--sub);border-bottom:1px solid var(--line);\n"
"  display:flex;align-items:center;justify-content:space-between;gap:8px;\n"
"}\n"
".card-h h2{margin:0;font-size:10.5px;font-weight:800;letter-spacing:.8px;text-transform:uppercase;color:var(--muted)}\n"
".card-h span{font-size:10px;font-weight:600;color:#8c959f}\n"
"\n"
"/* Engineering Metric Grids */\n"
".mgrid{display:grid;grid-template-columns:repeat(2,1fr);background:var(--line2);gap:1px}\n"
".mgrid.c3{grid-template-columns:repeat(3,1fr)}\n"
".mcell{background:var(--card);padding:9px 11px}\n"
".mcell .mk{font-size:10.5px;color:var(--muted);font-weight:500;display:block;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}\n"
".mcell .mv{font-size:15px;font-weight:700;color:var(--text);margin-top:2px;display:block}\n"
".mcell .mv .u{font-size:11px;font-weight:600;color:var(--muted);margin-left:2px}\n"
".mcell .ms{font-size:10px;color:#8c959f;margin-top:2px;display:block}\n"
"\n"
"/* Thermal / Linear Meter Rows */\n"
".mrow{padding:8px 12px;border-bottom:1px solid var(--line2)}\n"
".mrow:last-child{border-bottom:0}\n"
".mrow-top{display:flex;justify-content:space-between;align-items:baseline;gap:8px}\n"
".mrow .mk{font-size:12px;color:var(--muted);font-weight:500}\n"
".mrow .mk small{color:#8c959f;font-size:10px;margin-left:4px}\n"
".mrow .mv{font-size:13.5px;font-weight:700;color:var(--text)}\n"
".mrow .mv .u{font-size:10.5px;font-weight:600;color:var(--muted);margin-left:2px}\n"
".tbar{height:4px;background:#e6eaee;border-radius:2px;margin-top:5px;overflow:hidden}\n"
".tbar i{display:block;height:100%;background:var(--acc);border-radius:2px;transition:width .25s ease}\n"
".tbar i.warn{background:var(--warn)}\n"
".tbar i.bad{background:var(--bad)}\n"
"\n"
"/* Status Pills & Text */\n"
".pill{display:inline-block;font-size:10px;font-weight:700;letter-spacing:.4px;text-transform:uppercase;padding:2px 7px;border-radius:4px}\n"
".pill.ok{background:var(--ok-bg);color:var(--ok)}\n"
".pill.off{background:var(--off-bg);color:var(--off)}\n"
".pill.warn{background:var(--warn-bg);color:var(--warn)}\n"
".pill.bad{background:var(--bad-bg);color:var(--bad)}\n"
".c-ok{color:var(--ok)!important}\n"
".c-warn{color:var(--warn)!important}\n"
".c-bad{color:var(--bad)!important}\n"
".c-dim{color:var(--off)!important}\n"
"\n"
"/* Cells: Bar Chart + 7x2 Matrix */\n"
".cbar-wrap{padding:12px 10px 6px;border-bottom:1px solid var(--line2)}\n"
".cbar-plot{position:relative;height:86px;display:grid;grid-template-columns:repeat(14,1fr);gap:4px;align-items:end;padding-top:14px}\n"
".cbar-avg{position:absolute;left:0;right:0;border-top:1px dashed #9aa3ad;pointer-events:none;z-index:2}\n"
".cbar-avg span{position:absolute;right:0;top:-13px;font-size:9px;font-weight:700;color:var(--muted);background:var(--card);padding:0 3px}\n"
".cbar-col{height:100%;display:flex;flex-direction:column;justify-content:flex-end;align-items:center;cursor:pointer}\n"
".cbar-fill{width:100%;min-height:4px;border-radius:2px 2px 0 0;background:var(--acc);transition:height .2s ease}\n"
".cbar-fill.low{background:var(--bad)}\n"
".cbar-fill.sel{outline:2px solid var(--text);outline-offset:1px}\n"
".cbar-lbl{font-size:9px;color:var(--muted);margin-top:3px;font-weight:600}\n"
"\n"
".cgrid{display:grid;grid-template-columns:repeat(7,1fr);gap:5px;padding:10px}\n"
"@media(max-width:420px){.cgrid{grid-template-columns:repeat(4,1fr)}}\n"
".cell{\n"
"  background:var(--sub);border:1px solid var(--line);border-radius:6px;\n"
"  padding:6px 2px;text-align:center;cursor:pointer;\n"
"}\n"
".cell .cv{font-size:11px;font-weight:700;line-height:1.1}\n"
".cell .ci{font-size:9px;color:var(--muted);margin-top:2px;font-weight:600}\n"
".cell.low{background:var(--bad-bg);border-color:#e4b4af}\n"
".cell.low .cv{color:var(--bad)}\n"
".cell.sel{border-color:var(--acc);box-shadow:0 0 0 1.5px var(--acc);background:var(--card)}\n"
".c-insp{padding:9px 12px;background:var(--sub);border-top:1px solid var(--line2);font-size:11.5px;color:var(--muted);display:flex;justify-content:space-between;flex-wrap:wrap;gap:6px}\n"
".c-insp b{color:var(--text)}\n"
"\n"
"/* Compact 14S Table */\n"
".ctbl{width:100%;border-collapse:collapse;font-size:12px}\n"
".ctbl th{padding:7px 8px;text-align:right;font-size:10px;text-transform:uppercase;letter-spacing:.5px;color:var(--muted);border-bottom:1px solid var(--line);background:var(--sub)}\n"
".ctbl th:first-child,.ctbl td:first-child{text-align:left;padding-left:12px}\n"
".ctbl td{padding:6px 8px;text-align:right;border-bottom:1px solid var(--line2);font-weight:600}\n"
".ctbl tr:last-child td{border-bottom:0}\n"
".ctbl td:first-child{color:var(--muted)}\n"
".ctbl td:last-child{padding-right:12px}\n"
"\n"
"/* Switchboard Grid */\n"
".swgrid{display:grid;grid-template-columns:repeat(3,1fr);gap:6px;padding:10px}\n"
"@media(max-width:400px){.swgrid{grid-template-columns:repeat(2,1fr)}}\n"
".swtile{\n"
"  border:1px solid var(--line);background:var(--sub);border-radius:7px;padding:8px 9px;\n"
"  display:flex;flex-direction:column;justify-content:space-between;gap:5px;\n"
"}\n"
".swtile .sk{font-size:10.5px;color:var(--muted);font-weight:600}\n"
".swtile .sv{font-size:11px;font-weight:800;text-transform:uppercase;letter-spacing:.3px;color:var(--off)}\n"
".swtile.on{background:var(--ok-bg);border-color:#b8d8c8}\n"
".swtile.on .sv{color:var(--ok)}\n"
".swtile.warn{background:var(--warn-bg);border-color:#e5ce9c}\n"
".swtile.warn .sv{color:var(--warn)}\n"
"\n"
"/* Mode Banner */\n"
".mbanner{display:grid;grid-template-columns:1.2fr 1fr;gap:8px;margin-bottom:10px}\n"
".mbanner .kpi{margin:0}\n"
"\n"
"/* Sub-tabs & Controls */\n"
".subtab{display:grid;grid-template-columns:1fr 1fr;gap:6px;margin-bottom:10px}\n"
".subtab button{\n"
"  padding:9px 8px;border:1px solid var(--line);background:var(--card);color:var(--muted);\n"
"  border-radius:8px;font:700 12px/1 inherit;cursor:pointer;\n"
"}\n"
".subtab button.active{background:var(--acc);border-color:var(--acc);color:#fff}\n"
".ctrl-bar{display:flex;gap:8px;flex-wrap:wrap;padding:10px 12px;border-bottom:1px solid var(--line2);align-items:center}\n"
"select.sel{\n"
"  flex:1;min-width:170px;background:var(--sub);color:var(--text);\n"
"  border:1px solid var(--line);border-radius:6px;padding:7px 9px;font:600 12.5px inherit;\n"
"}\n"
".btn{\n"
"  border:1px solid var(--line);background:var(--sub);color:var(--text);\n"
"  border-radius:6px;padding:7px 13px;font:700 12px/1 inherit;cursor:pointer;\n"
"}\n"
".btn.pri{background:var(--acc);border-color:var(--acc);color:#fff}\n"
".btn.active{background:var(--acc);border-color:var(--acc);color:#fff}\n"
".btn:disabled{opacity:.45;cursor:not-allowed}\n"
".cstatus{padding:7px 12px;font-size:11.5px;color:var(--muted);background:var(--sub);border-bottom:1px solid var(--line2)}\n"
".cv-box{padding:8px 8px 6px}\n"
"canvas.plot{width:100%;height:210px;display:block}\n"
".warn-box{\n"
"  display:none;background:var(--bad-bg);border:1px solid #e4b4af;color:var(--bad);\n"
"  border-radius:8px;padding:10px 12px;font-size:11.5px;font-weight:600;margin-bottom:10px;line-height:1.45;\n"
"}\n"
".cs{padding:6px 12px;font-size:11.5px;color:var(--muted);border-bottom:1px solid var(--line2);line-height:1.5}\n"
"\n"
"/* Footer */\n"
"footer{max-width:640px;margin:16px auto 0;padding:0 12px;text-align:center;font-size:11px;color:var(--muted);line-height:1.6}\n"
".bmc{\n"
"  display:inline-block;margin-top:6px;background:#f5d547;color:#1e2329;\n"
"  padding:5px 12px;border-radius:6px;font-size:11px;font-weight:700;text-decoration:none;border:1px solid #dfc035;\n"
"}\n"
"\n"
"/* --- mobile hardening: long fault labels wrap, grids never overflow --- */\n"
".mgrid{grid-template-columns:repeat(2,minmax(0,1fr))}\n"
".mgrid.c3{grid-template-columns:repeat(3,minmax(0,1fr))}\n"
".hero{grid-template-columns:repeat(2,minmax(0,1fr))}\n"
".mcell{min-width:0}\n"
"#faults .mcell .mk{white-space:normal;overflow:visible;text-overflow:clip;line-height:1.25;word-break:break-word}\n"
"@media(max-width:560px){\n"
"  #faults .mgrid.c3{grid-template-columns:repeat(2,minmax(0,1fr))}\n"
"}\n"
"@media(max-width:380px){\n"
"  #faults .mgrid.c3{grid-template-columns:minmax(0,1fr)}\n"
"  .hero{grid-template-columns:minmax(0,1fr)}\n"
"}\n"
"</style>\n"
"</head>\n"
"<body>\n"
"\n"
"<header>\n"
"  <div class=\"hd-top\">\n"
"    <div>\n"
"      <div class=\"brand\"><h1>A-OBD</h1><span class=\"ver\">v6</span></div>\n"
"      <div class=\"hd-sub\">Battery &amp; Vehicle Diagnostics</div>\n"
"    </div>\n"
"    <span class=\"pill off\" id=\"hd_mode\">--</span>\n"
"  </div>\n"
"  <div class=\"hd-chips\">\n"
"    <span class=\"chip\"><i class=\"dot\" id=\"hd_dot\"></i><b id=\"hd_link\">Connecting</b></span>\n"
"    <span class=\"chip\">SoC <b class=\"mono\" id=\"hd_soc\">--</b></span>\n"
"    <span class=\"chip\">Pack <b class=\"mono\" id=\"hd_volt\">--</b></span>\n"
"    <span class=\"chip\">Range <b class=\"mono\" id=\"hd_range\">--</b></span>\n"
"  </div>\n"
"</header>\n"
"\n"
"<nav class=\"tabs\">\n"
"  <div class=\"tabs-in\">\n"
"    <button class=\"tab active\" id=\"tb_bms\" onclick=\"showTab('bms')\">BMS</button>\n"
"    <button class=\"tab\" id=\"tb_cells\" onclick=\"showTab('cells')\">Cells</button>\n"
"    <button class=\"tab\" id=\"tb_charger\" onclick=\"showTab('charger')\">Charger</button>\n"
"    <button class=\"tab\" id=\"tb_motor\" onclick=\"showTab('motor')\">Motor</button>\n"
"    <button class=\"tab\" id=\"tb_inputs\" onclick=\"showTab('inputs')\">Inputs</button>\n"
"    <button class=\"tab\" id=\"tb_gtw\" onclick=\"showTab('gtw')\">Gateway</button>\n"
"    <button class=\"tab\" id=\"tb_faults\" onclick=\"showTab('faults')\">Faults<span id=\"faultDot\" style=\"display:none;width:6px;height:6px;border-radius:50%;background:var(--bad,#b4372d);margin-left:5px;vertical-align:middle\"></span></button>\n"
"    <button class=\"tab\" id=\"tb_chart\" onclick=\"showTab('chart')\">Chart</button>\n"
"    <button class=\"tab\" id=\"tb_update\" onclick=\"showTab('update')\">Update</button>\n"
"  </div>\n"
"</nav>\n"
"\n"
"<div class=\"wrap\">\n"
"\n"
"<!-- ======================= BMS ======================= -->\n"
"<section class=\"panel active\" id=\"bms\">\n"
"  <div class=\"hero\">\n"
"    <div class=\"kpi\">\n"
"      <div class=\"lbl\"><span>SoC</span><span>actual</span></div>\n"
"      <div class=\"val mono\"><span id=\"soc\">--</span><span class=\"u\">%</span></div>\n"
"      <div class=\"sub mono\">Delta <span id=\"bdelta\">--</span> %</div>\n"
"      <div class=\"bar\"><i id=\"bar_soc\" style=\"width:0%\"></i></div>\n"
"    </div>\n"
"    <div class=\"kpi\">\n"
"      <div class=\"lbl\"><span>SoH</span><span>pack</span></div>\n"
"      <div class=\"val mono\"><span id=\"soh\">--</span><span class=\"u\">%</span></div>\n"
"      <div class=\"sub mono\">Spread <span id=\"soh_spread\">--</span> %</div>\n"
"      <div class=\"bar\"><i id=\"bar_soh\" style=\"width:0%\"></i></div>\n"
"    </div>\n"
"    <div class=\"kpi\">\n"
"      <div class=\"lbl\"><span>Pack Voltage</span><span>14S</span></div>\n"
"      <div class=\"val mono\"><span id=\"volt\">--</span><span class=\"u\">V</span></div>\n"
"      <div class=\"sub mono\">Avg <span id=\"v_avg\">--</span> V/cell</div>\n"
"    </div>\n"
"    <div class=\"kpi\">\n"
"      <div class=\"lbl\"><span>Imbalance</span><span id=\"imb_tag\">--</span></div>\n"
"      <div class=\"val mono\"><span id=\"imb_mv\">--</span><span class=\"u\">mV</span></div>\n"
"      <div class=\"sub mono\"><span id=\"imb_v\">--</span> V</div>\n"
"      <div class=\"bar\"><i id=\"bar_imb\" style=\"width:0%\"></i></div>\n"
"    </div>\n"
"  </div>\n"
"\n"
"  <div class=\"card\">\n"
"    <div class=\"card-h\"><h2>Pack Current &amp; Energy</h2><span>live</span></div>\n"
"    <div class=\"mgrid c3\">\n"
"      <div class=\"mcell\"><span class=\"mk\">Pack Current</span><span class=\"mv mono\" id=\"xci\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">State of Energy</span><span class=\"mv mono\" id=\"xsoe\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">Balancing</span><span class=\"mv\" id=\"bms_bal\">--</span></div>\n"
"    </div>\n"
"  </div>\n"
"\n"
"  <div class=\"card\">\n"
"    <div class=\"card-h\"><h2>State Estimates</h2><span>modelled</span></div>\n"
"    <div class=\"mgrid\">\n"
"      <div class=\"mcell\"><span class=\"mk\">SoC (Raw)</span><span class=\"mv mono\" id=\"soc_raw\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">SoC (EKF)</span><span class=\"mv mono\" id=\"xsekf\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">Max SoC</span><span class=\"mv mono\" id=\"xmsoc\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">Min SoC Est</span><span class=\"mv mono\" id=\"xminsoc\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">Min V1 Est</span><span class=\"mv mono\" id=\"xv1\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">Min V2 Est</span><span class=\"mv mono\" id=\"xv2\">--</span></div>\n"
"    </div>\n"
"  </div>\n"
"\n"
"  <div class=\"card\">\n"
"    <div class=\"card-h\"><h2>Cell SoH Range</h2><span>14S</span></div>\n"
"    <div class=\"mgrid c3\">\n"
"      <div class=\"mcell\"><span class=\"mk\">Max Cell SoH</span><span class=\"mv mono\" id=\"cmax\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">Min Cell SoH</span><span class=\"mv mono\" id=\"cmin\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">Spread</span><span class=\"mv mono\" id=\"cspread\">--</span></div>\n"
"    </div>\n"
"  </div>\n"
"\n"
"  <div class=\"card\">\n"
"    <div class=\"card-h\"><h2>Current Limits</h2><span>derated &amp; ChgAlg</span></div>\n"
"    <div class=\"mgrid\">\n"
"      <div class=\"mcell\"><span class=\"mk\">Derated Discharge I</span><span class=\"mv mono\" id=\"xdd\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">Derated Charge I</span><span class=\"mv mono\" id=\"xdc\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">Derated Regen I</span><span class=\"mv mono\" id=\"xdr\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">Discharge Limit (Temp)</span><span class=\"mv mono\" id=\"xdl\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">ChgAlg I CellRule</span><span class=\"mv mono\" id=\"xcr\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">ChgAlg I Cmd Rate Ltd</span><span class=\"mv mono\" id=\"xcrl\">--</span></div>\n"
"      <div class=\"mcell\" style=\"grid-column:span 2\"><span class=\"mk\">ChgAlg I Post Quantizer</span><span class=\"mv mono\" id=\"xcpq\">--</span></div>\n"
"    </div>\n"
"  </div>\n"
"\n"
"  <div class=\"card\">\n"
"    <div class=\"card-h\"><h2>BMS Board Diagnostics</h2><span>0x154 &middot; 0x155</span></div>\n"
"    <div class=\"mgrid c3\">\n"
"      <div class=\"mcell\"><span class=\"mk\">Board Temp Ref</span><span class=\"mv mono\" id=\"xbtref\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">VREF2</span><span class=\"mv mono\" id=\"xvref2\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">VREF3</span><span class=\"mv mono\" id=\"xvref3\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">MOSFET Pwr V</span><span class=\"mv mono\" id=\"xmosv\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">AFE VREG</span><span class=\"mv mono\" id=\"xafev\">--</span></div>\n"
"    </div>\n"
"  </div>\n"
"</section>\n"
"\n"
"<!-- ======================= CELLS ======================= -->\n"
"<section class=\"panel\" id=\"cells\">\n"
"  <div class=\"card\">\n"
"    <div class=\"card-h\"><h2>14S Cell Voltage Profile</h2><span>tap cell to inspect</span></div>\n"
"    <div class=\"cbar-wrap\">\n"
"      <div class=\"cbar-plot\" id=\"cbarPlot\">\n"
"        <div class=\"cbar-avg\" id=\"cbarAvg\" style=\"bottom:50%\"><span class=\"mono\" id=\"cbarAvgTxt\">avg --</span></div>\n"
"      </div>\n"
"    </div>\n"
"    <div class=\"cgrid\" id=\"cellGrid\"></div>\n"
"    <div class=\"c-insp\" id=\"cellInsp\"><span>Tap any cell (#1&ndash;#14) for detailed voltage, SoH, and SoC.</span></div>\n"
"  </div>\n"
"\n"
"  <div class=\"card\">\n"
"    <div class=\"card-h\"><h2>All Cells (14S)</h2><span>SoH / SoC / Voltage</span></div>\n"
"    <table class=\"ctbl mono\">\n"
"      <thead><tr><th>Cell</th><th>SoH</th><th>SoC</th><th>Voltage</th></tr></thead>\n"
"      <tbody id=\"celltable\"></tbody>\n"
"    </table>\n"
"  </div>\n"
"\n"
"  <div class=\"card\">\n"
"    <div class=\"card-h\"><h2>Pack &amp; BMS Temperatures</h2><span>NMC &amp; board</span></div>\n"
"    <div class=\"mrow\"><div class=\"mrow-top\"><span class=\"mk\">Cell Temp 1</span><span class=\"mv mono\" id=\"xct0\">--</span></div><div class=\"tbar\"><i id=\"b_ct0\" style=\"width:0%\"></i></div></div>\n"
"    <div class=\"mrow\"><div class=\"mrow-top\"><span class=\"mk\">Cell Temp 2</span><span class=\"mv mono\" id=\"xct1\">--</span></div><div class=\"tbar\"><i id=\"b_ct1\" style=\"width:0%\"></i></div></div>\n"
"    <div class=\"mrow\"><div class=\"mrow-top\"><span class=\"mk\">Cell Temp 3</span><span class=\"mv mono\" id=\"xct2\">--</span></div><div class=\"tbar\"><i id=\"b_ct2\" style=\"width:0%\"></i></div></div>\n"
"    <div class=\"mrow\"><div class=\"mrow-top\"><span class=\"mk\">Cell Temp 4</span><span class=\"mv mono\" id=\"xct3\">--</span></div><div class=\"tbar\"><i id=\"b_ct3\" style=\"width:0%\"></i></div></div>\n"
"    <div class=\"mrow\"><div class=\"mrow-top\"><span class=\"mk\">Cell Temp 5 <small>[unused on NMC]</small></span><span class=\"mv mono c-dim\" id=\"xct4\">--</span></div></div>\n"
"    <div class=\"mrow\"><div class=\"mrow-top\"><span class=\"mk\">AFE Die Temp</span><span class=\"mv mono\" id=\"xdie\">--</span></div><div class=\"tbar\"><i id=\"b_die\" style=\"width:0%\"></i></div></div>\n"
"    <div class=\"mrow\"><div class=\"mrow-top\"><span class=\"mk\">FET Temp <small>[probable]</small></span><span class=\"mv mono\" id=\"xeft\">--</span></div><div class=\"tbar\"><i id=\"b_eft\" style=\"width:0%\"></i></div></div>\n"
"    <div class=\"mrow\"><div class=\"mrow-top\"><span class=\"mk\">ECI Temp <small>[probable]</small></span><span class=\"mv mono\" id=\"xeci\">--</span></div><div class=\"tbar\"><i id=\"b_eci\" style=\"width:0%\"></i></div></div>\n"
"    <div class=\"mrow\"><div class=\"mrow-top\"><span class=\"mk\">Sense Resistor Temp <small>[probable]</small></span><span class=\"mv mono\" id=\"xsr\">--</span></div><div class=\"tbar\"><i id=\"b_sr\" style=\"width:0%\"></i></div></div>\n"
"  </div>\n"
"</section>\n"
"\n"
"<!-- ======================= CHARGER ======================= -->\n"
"<section class=\"panel\" id=\"charger\">\n"
"  <div class=\"hero\">\n"
"    <div class=\"kpi\">\n"
"      <div class=\"lbl\"><span>Charger Out</span><span class=\"pill off\" id=\"cconnected\">--</span></div>\n"
"      <div class=\"val mono\"><span id=\"coutv\">--</span><span class=\"u\">V</span></div>\n"
"      <div class=\"sub mono\">Current <span id=\"couti\">--</span> A</div>\n"
"    </div>\n"
"    <div class=\"kpi\">\n"
"      <div class=\"lbl\"><span>Power</span><span>calc</span></div>\n"
"      <div class=\"val mono\" id=\"cwatts\">--</div>\n"
"      <div class=\"sub mono\">AC In <span id=\"cinv\">--</span> V</div>\n"
"    </div>\n"
"  </div>\n"
"\n"
"  <div class=\"card\">\n"
"    <div class=\"card-h\"><h2>Charger Status &amp; Cooling</h2><span>hardware</span></div>\n"
"    <div class=\"mgrid\">\n"
"      <div class=\"mcell\"><span class=\"mk\">Output Voltage</span><span class=\"mv mono\" id=\"coutv2\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">Output Current</span><span class=\"mv mono\" id=\"couti2\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">Input Voltage</span><span class=\"mv mono\" id=\"cinv2\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">Balancing State</span><span class=\"mv\" id=\"bal\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">Fan Speed 1</span><span class=\"mv mono\" id=\"cfan1\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">Fan Speed 2</span><span class=\"mv mono\" id=\"cfan2\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">Charger Lock 1</span><span class=\"mv\" id=\"clock1\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">Charger Lock 2</span><span class=\"mv\" id=\"clock2\">--</span></div>\n"
"    </div>\n"
"  </div>\n"
"\n"
"  <div class=\"card\">\n"
"    <div class=\"card-h\"><h2>Charger Handshake</h2><span>0x190 &middot; 0x420-0x422 &middot; 0x460</span></div>\n"
"    <div class=\"mgrid c3\">\n"
"      <div class=\"mcell\"><span class=\"mk\">Charger Mode</span><span class=\"mv mono\" id=\"xcmode\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">Charger UID</span><span class=\"mv mono\" id=\"xcuid\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">ACK / NACK</span><span class=\"mv mono\" id=\"xcack\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">NACK Reason</span><span class=\"mv mono\" id=\"xcnack\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">Charger FW</span><span class=\"mv mono\" id=\"xchfw\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">Current Ref</span><span class=\"mv mono\" id=\"xciref\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">Do CV</span><span class=\"mv\" id=\"xcdocv\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">Stop Charging</span><span class=\"mv mono\" id=\"xcstop\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">SoC Limit</span><span class=\"mv mono\" id=\"xcsoclim\">--</span></div>\n"
"    </div>\n"
"  </div>\n"
"</section>\n"
"\n"
"<!-- ======================= MOTOR ======================= -->\n"
"<section class=\"panel\" id=\"motor\">\n"
"  <div class=\"mbanner\">\n"
"    <div class=\"kpi\">\n"
"      <div class=\"lbl\"><span>Drive Mode</span><span>active</span></div>\n"
"      <div class=\"val\" id=\"mode\">--</div>\n"
"      <div class=\"sub\">Forced Eco <b id=\"feco\">--</b> &middot; Smart Eco <b id=\"seco\">--</b></div>\n"
"    </div>\n"
"    <div class=\"kpi\">\n"
"      <div class=\"lbl\"><span>Est. Range</span><span>dash</span></div>\n"
"      <div class=\"val mono\"><span id=\"range\">--</span><span class=\"u\">km</span></div>\n"
"      <div class=\"sub mono\">RPM <span id=\"rpm_sub\">--</span></div>\n"
"    </div>\n"
"  </div>\n"
"\n"
"  <div class=\"card\">\n"
"    <div class=\"card-h\"><h2>Drivetrain</h2><span>motor &amp; controller</span></div>\n"
"    <div class=\"mgrid\">\n"
"      <div class=\"mcell\"><span class=\"mk\">Motor RPM</span><span class=\"mv mono\" id=\"rpm\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">Motor Battery Current</span><span class=\"mv mono\" id=\"mbi\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">Motor Ctrl RPM</span><span class=\"mv mono\" id=\"xmcrpm\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">Motor MCU Temp</span><span class=\"mv mono\" id=\"xmcut\">--</span></div>\n"
"    </div>\n"
"    <div class=\"mrow\"><div class=\"mrow-top\"><span class=\"mk\">Motor Temperature</span><span class=\"mv mono\" id=\"mt\">--</span></div><div class=\"tbar\"><i id=\"b_mt\" style=\"width:0%\"></i></div></div>\n"
"    <div class=\"mrow\"><div class=\"mrow-top\"><span class=\"mk\">Controller Temp</span><span class=\"mv mono\" id=\"ctemp\">--</span></div><div class=\"tbar\"><i id=\"b_ctemp\" style=\"width:0%\"></i></div></div>\n"
"  </div>\n"
"\n"
"  <div class=\"card\">\n"
"    <div class=\"card-h\"><h2>Throttle</h2><span>hall channels</span></div>\n"
"    <div class=\"mrow\"><div class=\"mrow-top\"><span class=\"mk\">Throttle Out</span><span class=\"mv mono\" id=\"thro\">--</span></div><div class=\"tbar\"><i id=\"b_thro\" style=\"width:0%\"></i></div></div>\n"
"    <div class=\"mrow\"><div class=\"mrow-top\"><span class=\"mk\">Throttle 1</span><span class=\"mv mono\" id=\"thr1\">--</span></div><div class=\"tbar\"><i id=\"b_thr1\" style=\"width:0%\"></i></div></div>\n"
"    <div class=\"mrow\"><div class=\"mrow-top\"><span class=\"mk\">Throttle 3</span><span class=\"mv mono\" id=\"thr3\">--</span></div><div class=\"tbar\"><i id=\"b_thr3\" style=\"width:0%\"></i></div></div>\n"
"  </div>\n"
"</section>\n"
"\n"
"<!-- ======================= INPUTS (SWITCHES & ENV) ======================= -->\n"
"<section class=\"panel\" id=\"inputs\">\n"
"  <div class=\"card\">\n"
"    <div class=\"card-h\"><h2>Rider Controls &amp; Safety</h2><span>live switches</span></div>\n"
"    <div class=\"swgrid\">\n"
"      <div class=\"swtile\" id=\"sw_key\"><span class=\"sk\">Key</span><span class=\"sv\" id=\"key\">--</span></div>\n"
"      <div class=\"swtile\" id=\"sw_start\"><span class=\"sk\">Start Switch</span><span class=\"sv\" id=\"start\">--</span></div>\n"
"      <div class=\"swtile\" id=\"sw_kill\"><span class=\"sk\">Kill Switch</span><span class=\"sv\" id=\"kill\">--</span></div>\n"
"      <div class=\"swtile\" id=\"sw_stand\"><span class=\"sk\">Sidestand</span><span class=\"sv\" id=\"stand\">--</span></div>\n"
"      <div class=\"swtile\" id=\"sw_fbrake\"><span class=\"sk\">Front Brake</span><span class=\"sv\" id=\"fbrake\">--</span></div>\n"
"      <div class=\"swtile\" id=\"sw_rbrake\"><span class=\"sk\">Rear Brake</span><span class=\"sv\" id=\"rbrake\">--</span></div>\n"
"      <div class=\"swtile\" id=\"sw_hbeam\"><span class=\"sk\">High Beam</span><span class=\"sv\" id=\"hbeam\">--</span></div>\n"
"      <div class=\"swtile\" id=\"sw_horn\"><span class=\"sk\">Horn</span><span class=\"sv\" id=\"horn\">--</span></div>\n"
"      <div class=\"swtile\" id=\"sw_indl\"><span class=\"sk\">Indicator Left</span><span class=\"sv\" id=\"indl\">--</span></div>\n"
"      <div class=\"swtile\" id=\"sw_indr\"><span class=\"sk\">Indicator Right</span><span class=\"sv\" id=\"indr\">--</span></div>\n"
"      <div class=\"swtile\" id=\"sw_indc\"><span class=\"sk\">Indicator Center</span><span class=\"sv\" id=\"indc\">--</span></div>\n"
"      <div class=\"swtile\" id=\"sw_storage\"><span class=\"sk\">Storage Switch</span><span class=\"sv\" id=\"storage\">--</span></div>\n"
"    </div>\n"
"  </div>\n"
"\n"
"  <div class=\"card\">\n"
"    <div class=\"card-h\"><h2>Body &amp; Environment</h2><span>auxiliary</span></div>\n"
"    <div class=\"mgrid c3\">\n"
"      <div class=\"mcell\"><span class=\"mk\">Seat Lock</span><span class=\"mv\" id=\"seatlock\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">Display Fan</span><span class=\"mv\" id=\"dfan\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">PDU Voltage</span><span class=\"mv mono\" id=\"pdu\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">Humidity</span><span class=\"mv mono\" id=\"hum\">--</span></div>\n"
"      <div class=\"mcell\" style=\"grid-column:span 2\"><span class=\"mk\">Ambient Temp</span><span class=\"mv mono\" id=\"amb\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">Nav Joystick</span><span class=\"mv mono\" id=\"xnav\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">Park Assist A</span><span class=\"mv mono\" id=\"xpka\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">Park Assist B</span><span class=\"mv mono\" id=\"xpkb\">--</span></div>\n"
"    </div>\n"
"  </div>\n"
"</section>\n"
"\n"
"<!-- ======================= GATEWAY ======================= -->\n"
"<section class=\"panel\" id=\"gtw\">\n"
"  <div class=\"hero\">\n"
"    <div class=\"kpi\">\n"
"      <div class=\"lbl\"><span>Odometer</span><span>total</span></div>\n"
"      <div class=\"val mono\" id=\"xodo\">--</div>\n"
"      <div class=\"sub\">Vehicle distance</div>\n"
"    </div>\n"
"    <div class=\"kpi\">\n"
"      <div class=\"lbl\"><span>Battery BIN</span><span>pack ID</span></div>\n"
"      <div class=\"val mono\" style=\"font-size:17px;word-break:break-all;padding-top:4px\" id=\"xbin\">--</div>\n"
"      <div class=\"sub\">BMS HW Rev <b id=\"xbhw\">--</b></div>\n"
"    </div>\n"
"  </div>\n"
"\n"
"  <div class=\"card\">\n"
"    <div class=\"card-h\"><h2>ECU Firmware Versions</h2><span>reported by CAN</span></div>\n"
"    <div class=\"mgrid\">\n"
"      <div class=\"mcell\"><span class=\"mk\">BMS Firmware</span><span class=\"mv mono\" id=\"xbfw\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">Body Module FW</span><span class=\"mv mono\" id=\"xcfw\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">Gateway Firmware</span><span class=\"mv mono\" id=\"xgfw\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">Motor Firmware</span><span class=\"mv mono\" id=\"xmfw\">--</span></div>\n"
"    </div>\n"
"  </div>\n"
"\n"
"  <div class=\"card\">\n"
"    <div class=\"card-h\"><h2>Vehicle Identity</h2><span>0x07A &middot; 0x091-0x093</span></div>\n"
"    <div class=\"mgrid\">\n"
"      <div class=\"mcell\" style=\"grid-column:span 2\"><span class=\"mk\">VIN</span><span class=\"mv mono\" id=\"xvin\">--</span></div>\n"
"      <div class=\"mcell\" style=\"grid-column:span 2\"><span class=\"mk\">Scooter ID</span><span class=\"mv mono\" id=\"xsid\">--</span></div>\n"
"    </div>\n"
"  </div>\n"
"\n"
"  <div class=\"card\">\n"
"    <div class=\"card-h\"><h2>Module Uptime</h2><span>raw</span></div>\n"
"    <div class=\"mgrid c3\">\n"
"      <div class=\"mcell\"><span class=\"mk\">Body Module</span><span class=\"mv mono\" id=\"xbup\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">Battery Module</span><span class=\"mv mono\" id=\"xbmsup\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">Diag Frame Age</span><span class=\"mv mono\" id=\"xdiag\">--</span></div>\n"
"    </div>\n"
"  </div>\n"
"</section>\n"
"\n"
"<!-- ======================= FAULTS ======================= -->\n"
"<section class=\"panel\" id=\"faults\">\n"
"  <div class=\"hero\">\n"
"    <div class=\"kpi\">\n"
"      <div class=\"lbl\"><span>System Faults</span><span>0x104</span></div>\n"
"      <div class=\"val mono\" id=\"flt_count\">--</div>\n"
"      <div class=\"sub\" id=\"flt_state\">waiting for data</div>\n"
"    </div>\n"
"    <div class=\"kpi\">\n"
"      <div class=\"lbl\"><span>Orientation</span><span>0x112</span></div>\n"
"      <div class=\"val mono\" id=\"morient\">--</div>\n"
"      <div class=\"sub\">raw byte 4</div>\n"
"    </div>\n"
"  </div>\n"
"\n"
"  <div class=\"card\">\n"
"    <div class=\"card-h\"><h2>Motion Sensor</h2><span>0x110 &middot; 0x112</span></div>\n"
"    <div class=\"mgrid c3\">\n"
"      <div class=\"mcell\"><span class=\"mk\">Roll</span><span class=\"mv mono\" id=\"mroll\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">Pitch</span><span class=\"mv mono\" id=\"mpitch\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">Yaw</span><span class=\"mv mono\" id=\"myaw\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">Accel X</span><span class=\"mv mono\" id=\"maccx\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">Accel Y</span><span class=\"mv mono\" id=\"maccy\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">Accel Z</span><span class=\"mv mono\" id=\"maccz\">--</span></div>\n"
"    </div>\n"
"  </div>\n"
"\n"
"  <div class=\"card\">\n"
"    <div class=\"card-h\"><h2>Module Health &amp; Power</h2><span>group 1</span></div>\n"
"    <div class=\"mgrid c3\">\n"
"      <div class=\"mcell\"><span class=\"mk\">Battery controller not responding</span><span class=\"mv mono\" id=\"flt_b0\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">Motor controller not responding</span><span class=\"mv mono\" id=\"flt_b1\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">Dashboard not responding</span><span class=\"mv mono\" id=\"flt_b2\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">Charger not responding</span><span class=\"mv mono\" id=\"flt_b3\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">High-power relay failed to turn on</span><span class=\"mv mono\" id=\"flt_b4\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">High-power relay failed to turn off</span><span class=\"mv mono\" id=\"flt_b5\">--</span></div>\n"
"    </div>\n"
"  </div>\n"
"  <div class=\"card\">\n"
"    <div class=\"card-h\"><h2>Lights &amp; Outputs</h2><span>group 2</span></div>\n"
"    <div class=\"mgrid c3\">\n"
"      <div class=\"mcell\"><span class=\"mk\">Charging plug not detected</span><span class=\"mv mono\" id=\"flt_b6\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">Tail lamp circuit fault</span><span class=\"mv mono\" id=\"flt_b7\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">Horn circuit fault</span><span class=\"mv mono\" id=\"flt_b8\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">Charging solenoid circuit fault</span><span class=\"mv mono\" id=\"flt_b9\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">Motor fan circuit fault</span><span class=\"mv mono\" id=\"flt_b10\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">Key-switched load fault</span><span class=\"mv mono\" id=\"flt_b11\">--</span></div>\n"
"    </div>\n"
"  </div>\n"
"  <div class=\"card\">\n"
"    <div class=\"card-h\"><h2>Indicators</h2><span>group 3</span></div>\n"
"    <div class=\"mgrid c3\">\n"
"      <div class=\"mcell\"><span class=\"mk\">Indicator fault</span><span class=\"mv mono\" id=\"flt_b12\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">Indicator wiring fault</span><span class=\"mv mono\" id=\"flt_b13\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">Left indicator open circuit</span><span class=\"mv mono\" id=\"flt_b14\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">Right indicator open circuit</span><span class=\"mv mono\" id=\"flt_b15\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">Left indicator short circuit</span><span class=\"mv mono\" id=\"flt_b16\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">Right indicator short circuit</span><span class=\"mv mono\" id=\"flt_b17\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">Left indicator single-flash fault</span><span class=\"mv mono\" id=\"flt_b18\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">Right indicator single-flash fault</span><span class=\"mv mono\" id=\"flt_b19\">--</span></div>\n"
"    </div>\n"
"  </div>\n"
"  <div class=\"card\">\n"
"    <div class=\"card-h\"><h2>Charging Solenoid</h2><span>group 4</span></div>\n"
"    <div class=\"mgrid c3\">\n"
"      <div class=\"mcell\"><span class=\"mk\">Solenoid lock fault</span><span class=\"mv mono\" id=\"flt_b20\">--</span></div>\n"
"      <div class=\"mcell\"><span class=\"mk\">Solenoid unlock fault</span><span class=\"mv mono\" id=\"flt_b21\">--</span></div>\n"
"    </div>\n"
"  </div>\n"
"</section>\n"
"\n"
"<!-- ======================= CHART & OFFLINE LOG ======================= -->\n"
"<section class=\"panel\" id=\"chart\">\n"
"  <div class=\"subtab\">\n"
"    <button class=\"active\" id=\"sub_live\" onclick=\"showSub('live')\">Live Chart (45s @ 2 Hz)</button>\n"
"    <button id=\"sub_off\" onclick=\"showSub('off')\">Offline Log (1 Hz)</button>\n"
"  </div>\n"
"\n"
"  <div id=\"subLive\">\n"
"    <div class=\"card\">\n"
"      <div class=\"card-h\"><h2>Live Signal Scope</h2><span>pauses other tabs</span></div>\n"
"      <div class=\"ctrl-bar\">\n"
"        <select class=\"sel\" id=\"chartField\">\n"
"          <option value=\"rpm\" data-unit=\"rpm\">Motor RPM</option>\n"
"          <option value=\"mt\" data-unit=\"\302\260C\">Motor Temp</option>\n"
"          <option value=\"ctemp\" data-unit=\"\302\260C\">Controller Temp</option>\n"
"          <option value=\"mbi\" data-unit=\"A\">Motor Current</option>\n"
"          <option value=\"soc\" data-unit=\"%\">SoC</option>\n"
"          <option value=\"volt\" data-unit=\"V\">Battery Voltage</option>\n"
"          <option value=\"coutv\" data-unit=\"V\">Charger Out V</option>\n"
"          <option value=\"couti\" data-unit=\"A\">Charger Out I</option>\n"
"          <option value=\"watts\" data-unit=\"W\">Charger Power</option>\n"
"          <option value=\"cinv\" data-unit=\"V\">Charger In V</option>\n"
"          <option value=\"pdu\" data-unit=\"V\">PDU Voltage</option>\n"
"          <option value=\"thro\" data-unit=\"%\">Throttle Out</option>\n"
"          <option value=\"thr1\" data-unit=\"%\">Throttle 1</option>\n"
"          <option value=\"thr3\" data-unit=\"%\">Throttle 3</option>\n"
"          <option value=\"hum\" data-unit=\"%\">Humidity</option>\n"
"          <option value=\"amb\" data-unit=\"\302\260C\">Ambient Temp</option>\n"
"          <option value=\"maxS\" data-unit=\"%\">Max Cell SoH</option>\n"
"          <option value=\"minS\" data-unit=\"%\">Min Cell SoH</option>\n"
"          <option value=\"soh\" data-unit=\"%\">SoH</option>\n"
"          <option value=\"fan1\" data-unit=\"rpm\">Charger Fan 1</option>\n"
"          <option value=\"fan2\" data-unit=\"rpm\">Charger Fan 2</option>\n"
"          <option value=\"range\" data-unit=\"km\">Range</option>\n"
"          <option value=\"imb\" data-unit=\"V\">Imbalance</option>\n"
"          <option value=\"bdelta\" data-unit=\"%\">Delta SoC</option>\n"
"          <option value=\"bal\" data-unit=\"-\">Balancing</option>\n"
"          <option value=\"ct0\" data-unit=\"\302\260C\">Cell Temp 1</option>\n"
"          <option value=\"ct1\" data-unit=\"\302\260C\">Cell Temp 2</option>\n"
"          <option value=\"ct2\" data-unit=\"\302\260C\">Cell Temp 3</option>\n"
"          <option value=\"ct3\" data-unit=\"\302\260C\">Cell Temp 4</option>\n"
"          <option value=\"ct4\" data-unit=\"\302\260C\">Cell Temp 5</option>\n"
"          <option value=\"die\" data-unit=\"\302\260C\">AFE Die Temp</option>\n"
"          <option value=\"eft\" data-unit=\"\302\260C\">FET Temp</option>\n"
"          <option value=\"eci\" data-unit=\"\302\260C\">ECI Temp</option>\n"
"          <option value=\"sr\" data-unit=\"\302\260C\">Sense Resistor Temp</option>\n"
"          <option value=\"ci\" data-unit=\"A\">Pack Current</option>\n"
"          <option value=\"dd\" data-unit=\"A\">Derated Discharge I</option>\n"
"          <option value=\"dc\" data-unit=\"A\">Derated Charge I</option>\n"
"          <option value=\"dr\" data-unit=\"A\">Derated Regen I</option>\n"
"          <option value=\"dl\" data-unit=\"A\">Discharge Limit (Temp)</option>\n"
"          <option value=\"cr\" data-unit=\"A\">ChgAlg I CellRule</option>\n"
"          <option value=\"crl\" data-unit=\"A\">ChgAlg I CmdRateLtd</option>\n"
"          <option value=\"cpq\" data-unit=\"A\">ChgAlg I PostQuant</option>\n"
"          <option value=\"soe\" data-unit=\"%\">State of Energy</option>\n"
"          <option value=\"sekf\" data-unit=\"%\">SoC (EKF)</option>\n"
"          <option value=\"msoc\" data-unit=\"%\">Max SoC</option>\n"
"          <option value=\"minsoc\" data-unit=\"%\">Min SoC Est</option>\n"
"          <option value=\"v1\" data-unit=\"V\">Min V1 Est</option>\n"
"          <option value=\"v2\" data-unit=\"V\">Min V2 Est</option>\n"
"          <option value=\"odo\" data-unit=\"km\">Odometer</option>\n"
"        </select>\n"
"        <button class=\"btn pri\" onclick=\"chartStart()\">Start</button>\n"
"        <button class=\"btn\" onclick=\"chartStop(false)\">Stop</button>\n"
"        <button class=\"btn\" id=\"chartDl\" onclick=\"chartDownload()\" disabled>CSV</button>\n"
"      </div>\n"
"      <div class=\"cstatus\" id=\"chartStatus\">Idle &mdash; pick a signal and press Start. Other readings pause while charting.</div>\n"
"      <div class=\"cv-box\"><canvas id=\"chartCv\" class=\"plot\" width=\"600\" height=\"240\"></canvas></div>\n"
"    </div>\n"
"  </div>\n"
"\n"
"  <div id=\"subOff\" style=\"display:none\">\n"
"    <div id=\"offWarn\" class=\"warn-box\"></div>\n"
"    <div class=\"card\">\n"
"      <div class=\"card-h\"><h2>Offline Log Sync</h2><span>WROOM 1 Hz ring buffer</span></div>\n"
"      <div class=\"mgrid c3\">\n"
"        <div class=\"mcell\"><span class=\"mk\">Delivery</span><span class=\"mv\" id=\"lkstat\" style=\"font-size:12px\">--</span></div>\n"
"        <div class=\"mcell\"><span class=\"mk\">Phone Storage</span><span class=\"mv\" id=\"lkstore\" style=\"font-size:12px\">--</span></div>\n"
"        <div class=\"mcell\"><span class=\"mk\">Stored Samples</span><span class=\"mv mono\" id=\"lkcount\">0</span></div>\n"
"        <div class=\"mcell\"><span class=\"mk\">Last Verified</span><span class=\"mv mono\" id=\"lkack\">--</span></div>\n"
"        <div class=\"mcell\"><span class=\"mk\">Not Recoverable</span><span class=\"mv mono\" id=\"lkdrop\">0</span></div>\n"
"        <div class=\"mcell\"><span class=\"mk\">Retries</span><span class=\"mv mono\" id=\"lkretry\">0</span></div>\n"
"      </div>\n"
"      <div class=\"ctrl-bar\" style=\"border-top:1px solid var(--line2);border-bottom:0\">\n"
"        <button class=\"btn pri\" id=\"btn_csv\" onclick=\"offExportCSV()\">Download CSV</button>\n"
"        <button class=\"btn\" onclick=\"offClearData()\">Clear Phone Data</button>\n"
"        <div style=\"flex:1\"></div>\n"
"        <button class=\"btn\" id=\"rb_300\" onclick=\"offRange(300)\">5m</button>\n"
"        <button class=\"btn active\" id=\"rb_900\" onclick=\"offRange(900)\">15m</button>\n"
"        <button class=\"btn\" id=\"rb_3600\" onclick=\"offRange(3600)\">1h</button>\n"
"      </div>\n"
"    </div>\n"
"\n"
"    <div class=\"card\"><div class=\"card-h\"><h2>Battery &mdash; Voltage / SoC</h2></div><div class=\"cs mono\" id=\"st_bat\">--</div><div class=\"cv-box\"><canvas id=\"ch_bat\" class=\"plot\"></canvas></div></div>\n"
"    <div class=\"card\"><div class=\"card-h\"><h2>Motor &mdash; Temp / Current / RPM</h2></div><div class=\"cs mono\" id=\"st_mot\">--</div><div class=\"cv-box\"><canvas id=\"ch_mot\" class=\"plot\"></canvas></div></div>\n"
"    <div class=\"card\"><div class=\"card-h\"><h2>Distance &mdash; Range / Odometer</h2></div><div class=\"cs mono\" id=\"st_dist\">--</div><div class=\"cv-box\"><canvas id=\"ch_dist\" class=\"plot\"></canvas></div></div>\n"
"    <div class=\"card\"><div class=\"card-h\"><h2>Ride Mode</h2></div><div class=\"cs mono\" id=\"st_mode\">--</div><div class=\"cv-box\"><canvas id=\"ch_mode\" class=\"plot\"></canvas></div></div>\n"
"  </div>\n"
"</section>\n"
"\n"
"<!-- ======================= UPDATE ======================= -->\n"
"<section class=\"panel\" id=\"update\">\n"
"  <div class=\"card\">\n"
"    <div class=\"card-h\"><h2>Firmware Update</h2><span>OTA</span></div>\n"
"    <div class=\"cs\" style=\"border-bottom:1px solid var(--line2)\">\n"
"      Board <b>WROOM</b> &middot; Current <b>v6</b> &middot; OTA slot <b>1.25 MB</b>\n"
"    </div>\n"
"    <div style=\"padding:12px\">\n"
"      <p style=\"margin:0 0 10px;font-size:12px;color:var(--muted);line-height:1.55\">\n"
"        Select the <b>app-only</b> firmware file (<code>.bin</code>, about 1 MB).\n"
"        Do not upload the 4 MB full-flash image &mdash; it will not fit and will be rejected.\n"
"        The device reboots automatically when flashing finishes. Keep this page open and stay\n"
"        connected to the A-OBD Wi-Fi until it comes back.\n"
"      </p>\n"
"      <input type=\"file\" id=\"fwFile\" accept=\".bin,application/octet-stream\"\n"
"             style=\"display:block;width:100%;font:600 12px inherit;color:var(--text);background:var(--sub);border:1px solid var(--line);border-radius:7px;padding:9px\">\n"
"      <div style=\"display:flex;gap:8px;margin-top:10px;flex-wrap:wrap\">\n"
"        <button class=\"btn pri\" id=\"fwBtn\" onclick=\"otaUpload()\">Upload &amp; Flash</button>\n"
"        <button class=\"btn\" onclick=\"otaReset()\">Clear</button>\n"
"      </div>\n"
"      <div class=\"bar\" style=\"margin-top:12px\"><i id=\"fwBar\" style=\"width:0%\"></i></div>\n"
"      <div class=\"cs\" id=\"fwStatus\" style=\"border:0;padding:8px 0 0\">Idle.</div>\n"
"    </div>\n"
"  </div>\n"
"  <div class=\"card\">\n"
"    <div class=\"card-h\"><h2>Before You Flash</h2><span>read this</span></div>\n"
"    <div class=\"cs\" style=\"border:0;padding:12px;line-height:1.6\">\n"
"      &bull; Use the <b>app-only</b> <code>.bin</code> built for <b>WROOM</b>. A C3 file will not run on a WROOM or S3.<br>\n"
"      &bull; If the upload stops or the power drops, the bootloader keeps the previous firmware and the device still boots.<br>\n"
"      &bull; The first v6 install must be done over USB. After that, this tab can update over Wi-Fi.<br>\n"
"      &bull; Updating pauses live readings for a few seconds. That is normal.\n"
"    </div>\n"
"  </div>\n"
"</section>\n"
"\n"
"</div>\n"
"\n"
"<footer>\n"
"  <div>A-OBD v6 &middot; Developed by <b>Community</b> &amp; <b>sam0_0</b> &middot; Independent, unofficial project</div>\n"
"  <a class=\"bmc\" href=\"https://www.buymeacoffee.com/sam0_0\" target=\"_blank\">Support this project &mdash; Buy Me a Coffee</a>\n"
"</footer>\n"
"\n"
"<script>\n"
"const $=id=>document.getElementById(id);\n"
"let curTab='bms', curSub='live', busy=false, selCell=-1, lastCells=null, otaBusy=false;\n"
"\n"
"function showTab(t){\n"
"  if(curTab==='chart'&&t!=='chart') chartStop(true);\n"
"  curTab=t;\n"
"  document.querySelectorAll('.panel').forEach(p=>p.classList.remove('active'));\n"
"  document.querySelectorAll('.tab').forEach(b=>b.classList.remove('active'));\n"
"  $(t).classList.add('active');\n"
"  $('tb_'+t).classList.add('active');\n"
"  if(t!=='chart'&&t!=='update') updateAll();\n"
"}\n"
"function showSub(s){\n"
"  curSub=s;\n"
"  $('sub_live').classList.toggle('active',s==='live');\n"
"  $('sub_off').classList.toggle('active',s==='off');\n"
"  $('subLive').style.display=(s==='live')?'':'none';\n"
"  $('subOff').style.display=(s==='off')?'':'none';\n"
"  if(s==='off') offOpen();\n"
"}\n"
"\n"
"function setText(id,val){const e=$(id);if(e)e.textContent=val;}\n"
"function setPill(id,on,onTxt,offTxt,clsOn){\n"
"  const e=$(id);if(!e)return;\n"
"  e.innerHTML='<span class=\"pill '+(on?(clsOn||'ok'):'off')+'\">'+(on?onTxt:offTxt)+'</span>';\n"
"}\n"
"function setSw(id,val,onTxt,offTxt,warnOn){\n"
"  const v=$(id), tile=$('sw_'+id);\n"
"  if(v) v.textContent=val?onTxt:offTxt;\n"
"  if(tile){\n"
"    tile.classList.remove('on','warn');\n"
"    if(val) tile.classList.add(warnOn?'warn':'on');\n"
"  }\n"
"}\n"
"function setBar(id,pct,warnAt,badAt){\n"
"  const e=$(id);if(!e)return;\n"
"  const w=Math.max(0,Math.min(100,pct));\n"
"  e.style.width=w+'%';\n"
"  e.className='';\n"
"  if(badAt!==undefined&&pct>=badAt) e.className='bad';\n"
"  else if(warnAt!==undefined&&pct>=warnAt) e.className='warn';\n"
"}\n"
"function setTempBar(id,degC,maxC){\n"
"  const e=$(id);if(!e)return;\n"
"  const pct=Math.max(0,Math.min(100,(degC/(maxC||80))*100));\n"
"  e.style.width=pct+'%';\n"
"  e.className=degC>=55?'bad':(degC>=42?'warn':'');\n"
"}\n"
"\n"
"// Build 14S cells DOM once\n"
"(function initCells(){\n"
"  let b='', g='', t='';\n"
"  for(let i=0;i<14;i++){\n"
"    b+='<div class=\"cbar-col\" onclick=\"pickCell('+i+')\"><div class=\"cbar-fill\" id=\"cb'+i+'\" style=\"height:50%\"></div><span class=\"cbar-lbl\">'+(i+1)+'</span></div>';\n"
"    g+='<div class=\"cell\" id=\"cg'+i+'\" onclick=\"pickCell('+i+')\"><div class=\"cv mono\" id=\"cgv'+i+'\">--</div><div class=\"ci\">#'+(i+1)+'</div></div>';\n"
"    t+='<tr><td>C'+(i+1)+'</td><td id=\"sh'+i+'\">--</td><td id=\"sc'+i+'\">--</td><td id=\"cv'+i+'\">--</td></tr>';\n"
"  }\n"
"  $('cbarPlot').insertAdjacentHTML('beforeend',b);\n"
"  $('cellGrid').innerHTML=g;\n"
"  $('celltable').innerHTML=t;\n"
"})();\n"
"\n"
"function pickCell(i){\n"
"  selCell=i;\n"
"  for(let k=0;k<14;k++){\n"
"    $('cg'+k).classList.toggle('sel',k===i);\n"
"    $('cb'+k).classList.toggle('sel',k===i);\n"
"  }\n"
"  renderCellInsp();\n"
"}\n"
"function renderCellInsp(){\n"
"  if(!lastCells||selCell<0)return;\n"
"  const c=lastCells, avg=c.v.reduce((a,x)=>a+x,0)/14;\n"
"  const v=c.v[selCell], dmv=(v-avg)*1000;\n"
"  $('cellInsp').innerHTML=\n"
"    '<span><b>Cell #'+(selCell+1)+'</b> &middot; '+v.toFixed(4)+' V ('+(dmv>=0?'+':'')+dmv.toFixed(1)+' mV vs avg)</span>'+\n"
"    '<span>SoH <b>'+c.h[selCell]+'%</b> &middot; SoC <b>'+(c.s[selCell]/100).toFixed(2)+'%</b></span>';\n"
"}\n"
"\n"
"function fmtUptime(ms){\n"
"  if(!ms||ms<0)return '--';\n"
"  const s=Math.floor(ms/1000);\n"
"  const d=Math.floor(s/86400),h=Math.floor((s%86400)/3600),m=Math.floor((s%3600)/60),sec=s%60;\n"
"  if(d)return d+'d '+h+'h '+m+'m';\n"
"  if(h)return h+'h '+m+'m '+sec+'s';\n"
"  if(m)return m+'m '+sec+'s';\n"
"  return sec+'s';\n"
"}\n"
"function setFault(id,on){\n"
"  const e=$(id);if(!e)return;\n"
"  e.textContent=on?'FAULT':'OK';\n"
"  e.className='mv mono '+(on?'c-bad':'c-ok');\n"
"}\n"
"\n"
"async function updateAll(){\n"
"  if(curTab==='chart'||curTab==='update'||otaBusy||busy)return;\n"
"  busy=true;\n"
"  try{\n"
"    const r=await fetch('/all',{cache:'no-store'});\n"
"    const j=await r.json();\n"
"    const d=j.d, c=j.c, ch=j.ch, x=j.x;\n"
"    {const fd=$('faultDot');if(fd)fd.style.display=(x.fltSeen&&x.flt)?'inline-block':'none';}\n"
"\n"
"    // Header always live\n"
"    $('hd_dot').className='dot ok';\n"
"    setText('hd_link','CAN Live');\n"
"    setText('hd_soc',d.soc.toFixed(1)+'%');\n"
"    setText('hd_volt',d.volt.toFixed(2)+'V');\n"
"    setText('hd_range',d.range+' km');\n"
"    const hm=$('hd_mode'); hm.textContent=d.mode; hm.className='pill '+(d.mode==='UNKNOWN'?'off':'ok');\n"
"\n"
"    if(curTab==='bms'){\n"
"      setText('soc',d.soc.toFixed(2));\n"
"      setText('bdelta',d.bdelta.toFixed(2));\n"
"      setBar('bar_soc',d.soc);\n"
"      setText('soh',d.soh.toFixed(2));\n"
"      setBar('bar_soh',d.soh);\n"
"      const sp=(c.maxS-c.minS);\n"
"      setText('soh_spread',sp.toFixed(2));\n"
"      setText('volt',d.volt.toFixed(2));\n"
"      setText('v_avg',(d.volt/14).toFixed(3));\n"
"\n"
"      const imbMv=d.imb*1000;\n"
"      setText('imb_mv',imbMv.toFixed(1));\n"
"      setText('imb_v',d.imb.toFixed(4));\n"
"      const itag=$('imb_tag');\n"
"      if(imbMv>=30){itag.textContent='high';itag.className='c-bad';}\n"
"      else if(imbMv>=15){itag.textContent='watch';itag.className='c-warn';}\n"
"      else{itag.textContent='ok';itag.className='c-ok';}\n"
"      setBar('bar_imb',Math.min(100,(imbMv/50)*100),30,60);\n"
"\n"
"      setText('xci',(x.ci/100).toFixed(2)+' A');\n"
"      setText('xsoe',(x.soe/100).toFixed(2)+' %');\n"
"      setPill('bms_bal',ch.bal>0,'Active ('+ch.bal+')','Idle (0)','warn');\n"
"\n"
"      setText('soc_raw',d.soc.toFixed(2)+' %');\n"
"      setText('xsekf',(x.sekf/100).toFixed(2)+' %');\n"
"      setText('xmsoc',(x.msoc/100).toFixed(2)+' %');\n"
"      setText('xminsoc',(x.minsoc/100).toFixed(2)+' %');\n"
"      setText('xv1',(x.v1/10000).toFixed(4)+' V');\n"
"      setText('xv2',(x.v2/10000).toFixed(4)+' V');\n"
"\n"
"      setText('cmax',c.maxS.toFixed(2)+' %');\n"
"      setText('cmin',c.minS.toFixed(2)+' %');\n"
"      setText('cspread',sp.toFixed(2)+' %');\n"
"\n"
"      setText('xdd',(x.dd/100).toFixed(2)+' A');\n"
"      setText('xdc',(x.dc/100).toFixed(2)+' A');\n"
"      setText('xdr',(x.dr/100).toFixed(2)+' A');\n"
"      setText('xdl',(x.dl/100).toFixed(2)+' A');\n"
"      setText('xcr',(x.cr/100).toFixed(2)+' A');\n"
"      setText('xcrl',(x.crl/100).toFixed(2)+' A');\n"
"      setText('xcpq',(x.cpq/100).toFixed(2)+' A');\n"
"      setText('xbtref',x.bdiagSeen?x.btref+' raw':'--');\n"
"      setText('xvref2',x.bdiagSeen?x.vref2+' raw':'--');\n"
"      setText('xvref3',x.bdiagSeen?x.vref3+' raw':'--');\n"
"      setText('xmosv',x.bdiagSeen?x.mosv+' raw':'--');\n"
"      setText('xafev',x.bdiagSeen?x.afev+' raw':'--');\n"
"    }else if(curTab==='cells'){\n"
"      lastCells=c;\n"
"      const avg=c.v.reduce((a,v)=>a+v,0)/14;\n"
"      let mn=Math.min(...c.v), mx=Math.max(...c.v);\n"
"      const span=Math.max(0.06,mx-mn);\n"
"      const lo=Math.min(mn,avg-span*0.5), hi=Math.max(mx,avg+span*0.5);\n"
"      const avgPct=((avg-lo)/(hi-lo))*100;\n"
"      $('cbarAvg').style.bottom=Math.max(10,Math.min(90,avgPct))+'%';\n"
"      setText('cbarAvgTxt','avg '+avg.toFixed(3)+'V');\n"
"\n"
"      let lowCnt=0;\n"
"      for(let i=0;i<14;i++){\n"
"        const v=c.v[i], off=Math.abs(v-avg)*1000, isLow=off>20;\n"
"        if(isLow) lowCnt++;\n"
"        const hp=Math.max(8,Math.min(100,((v-lo)/(hi-lo))*100));\n"
"        const bar=$('cb'+i);\n"
"        bar.style.height=hp+'%';\n"
"        bar.classList.toggle('low',isLow);\n"
"        $('cg'+i).classList.toggle('low',isLow);\n"
"        setText('cgv'+i,v.toFixed(3));\n"
"        setText('sh'+i,c.h[i]+' %');\n"
"        setText('sc'+i,(c.s[i]/100).toFixed(2)+' %');\n"
"        setText('cv'+i,v.toFixed(4)+' V');\n"
"      }\n"
"      if(selCell>=0) renderCellInsp();\n"
"      else $('cellInsp').innerHTML=lowCnt\n"
"        ? '<span class=\"c-bad\"><b>'+lowCnt+' cell(s)</b> &gt; 20 mV off pack avg ('+avg.toFixed(3)+' V). Tap a cell to inspect.</span>'\n"
"        : '<span>All 14 cells within 20 mV of avg ('+avg.toFixed(3)+' V). Tap any cell to inspect.</span>';\n"
"\n"
"      const T=v=>(v/100).toFixed(2)+' \\u00B0C';\n"
"      for(let i=0;i<4;i++){ setText('xct'+i,T(x.ct[i])); setTempBar('b_ct'+i,x.ct[i]/100,65); }\n"
"      setText('xct4',T(x.ct[4]));\n"
"      setText('xdie',T(x.die)); setTempBar('b_die',x.die/100,85);\n"
"      setText('xeft',T(x.eft)); setTempBar('b_eft',x.eft/100,85);\n"
"      setText('xeci',T(x.eci)); setTempBar('b_eci',x.eci/100,85);\n"
"      setText('xsr',T(x.sr));   setTempBar('b_sr',x.sr/100,85);\n"
"    }else if(curTab==='charger'){\n"
"      const cc=$('cconnected');\n"
"      cc.textContent=ch.cconnected?'Connected':'Disconnected';\n"
"      cc.className='pill '+(ch.cconnected?'ok':'off');\n"
"      setText('coutv',ch.coutv.toFixed(2));\n"
"      setText('couti',ch.couti.toFixed(2));\n"
"      setText('cinv',ch.cinv.toFixed(2));\n"
"      const w=ch.watts;\n"
"      setText('cwatts',w>=1000?(w/1000).toFixed(2)+' kW':w.toFixed(1)+' W');\n"
"      setText('coutv2',ch.coutv.toFixed(2)+' V');\n"
"      setText('couti2',ch.couti.toFixed(2)+' A');\n"
"      setText('cinv2',ch.cinv.toFixed(2)+' V');\n"
"      setPill('bal',ch.bal>0,'Active ('+ch.bal+')','Idle (0)','warn');\n"
"      setText('cfan1',ch.fan1+' rpm');\n"
"      setText('cfan2',ch.fan2+' rpm');\n"
"      setPill('clock1',ch.clock1,'Locked','Unlocked','ok');\n"
"      setPill('clock2',ch.clock2,'Locked','Unlocked','ok');\n"
"      setText('xcmode',x.chaSeen?x.cmode:'--');\n"
"      setText('xcuid',x.chaSeen?x.cuid:'--');\n"
"      setText('xcack',x.chaSeen?x.cack:'--');\n"
"      setText('xcnack',x.chaSeen?x.cnack:'--');\n"
"      setText('xchfw',x.chaSeen?x.chfw:'--');\n"
"      setText('xciref',x.chaSeen?x.ciref:'--');\n"
"      setPill('xcdocv',!!x.cdocv,'YES','NO','ok');\n"
"      setText('xcstop',x.chaSeen?x.cstop:'--');\n"
"      setText('xcsoclim',x.chaSeen?(x.csoclim/100).toFixed(2)+' %':'--');\n"
"    }else if(curTab==='motor'){\n"
"      setText('mode',d.mode);\n"
"      setText('feco',d.feco?'ON':'OFF');\n"
"      setText('seco',d.seco?'ON':'OFF');\n"
"      setText('range',d.range);\n"
"      setText('rpm_sub',d.rpm);\n"
"      setText('rpm',d.rpm+' rpm');\n"
"      setText('mbi',ch.mbi.toFixed(2)+' A');\n"
"      setText('mt',ch.mt.toFixed(1)+' \\u00B0C'); setTempBar('b_mt',ch.mt,100);\n"
"      setText('ctemp',ch.ctemp.toFixed(0)+' \\u00B0C'); setTempBar('b_ctemp',ch.ctemp,100);\n"
"      setText('thro',ch.thro.toFixed(0)+' %'); setBar('b_thro',ch.thro);\n"
"      setText('thr1',ch.thr1.toFixed(0)+' %'); setBar('b_thr1',ch.thr1);\n"
"      setText('thr3',ch.thr3.toFixed(0)+' %'); setBar('b_thr3',ch.thr3);\n"
"      setText('xmcrpm',x.motorSeen?x.mcrpm+' rpm':'--');\n"
"      setText('xmcut',x.motorSeen?x.mcut+' \\u00B0C':'--');\n"
"    }else if(curTab==='inputs'){\n"
"      setSw('key',d.key,'Enabled','Disabled');\n"
"      setSw('start',d.start,'Pressed','Not Pressed');\n"
"      setSw('kill',d.kill,'Pressed','Not Pressed',true);\n"
"      setSw('stand',d.stand,'DOWN','UP',true);\n"
"      setSw('fbrake',d.fbrake,'Pressed','Not Pressed');\n"
"      setSw('rbrake',d.rbrake,'Pressed','Not Pressed');\n"
"      setSw('hbeam',d.hbeam,'Pressed','Not Pressed');\n"
"      setSw('horn',d.horn,'Pressed','Not Pressed');\n"
"      setSw('indl',d.indl,'Pressed','Not Pressed');\n"
"      setSw('indr',d.indr,'Pressed','Not Pressed');\n"
"      setSw('indc',d.indc,'Pressed','Not Pressed');\n"
"      setSw('storage',d.storage,'Pressed','Not Pressed');\n"
"      setPill('seatlock',d.seat,'Locked','Unlocked','ok');\n"
"      setPill('dfan',d.dfan,'ON','OFF','ok');\n"
"      setText('pdu',ch.pdu.toFixed(2)+' V');\n"
"      setText('hum',d.hum.toFixed(2)+' %');\n"
"      setText('amb',d.amb.toFixed(2)+' \\u00B0C');\n"
"      setText('xnav',x.nav);\n"
"      setText('xpka',x.parkSeen?x.pka:'--');\n"
"      setText('xpkb',x.parkSeen?x.pkb:'--');\n"
"    }else if(curTab==='gtw'){\n"
"      setText('xodo',(x.odo/1000).toFixed(1)+' km');\n"
"      setText('xbin',x.bin||'--');\n"
"      setText('xbhw',x.bhw);\n"
"      const V=a=>a[0]+'.'+a[1]+'.'+a[2];\n"
"      setText('xbfw',V(x.bfw));\n"
"      setText('xcfw',V(x.cfw));\n"
"      setText('xgfw',V(x.gfw));\n"
"      setText('xmfw',V(x.mfw));\n"
"      setText('xvin',x.vin||'--');\n"
"      setText('xsid',x.sid||'--');\n"
"      setText('xbup',(x.bup==null?'--':x.bup));\n"
"      setText('xbmsup',x.bmsUpSeen?fmtUptime(x.bmsup):'--');\n"
"      setText('xdiag',x.diagage<0?'--':(x.diagage/1000).toFixed(1)+' s');\n"
"    }else if(curTab==='faults'){\n"
"      const seen=!!x.fltSeen;\n"
"      let fn=0;\n"
"      for(let i=0;i<22;i++){\n"
"        const on=seen&&!!(x.flt&(1<<i));\n"
"        if(on)fn++;\n"
"        setFault('flt_b'+i,on);\n"
"      }\n"
"      const fc=$('flt_count'), fs=$('flt_state');\n"
"      if(!seen){\n"
"        fc.textContent='--'; fs.textContent='waiting for data'; fs.className='sub';\n"
"      }else{\n"
"        fc.textContent=fn;\n"
"        fs.textContent=fn?(fn+' active fault'+(fn>1?'s':'')):'All clear';\n"
"        fs.className='sub '+(fn?'c-bad':'c-ok');\n"
"      }\n"
"      const A=v=>(v||0)/100;\n"
"      setText('mroll',A(x.roll).toFixed(2)+' \\u00B0');\n"
"      setText('mpitch',A(x.pitch).toFixed(2)+' \\u00B0');\n"
"      setText('myaw',A(x.yaw).toFixed(2)+' \\u00B0');\n"
"      setText('morient',(x.orient==null?'--':x.orient));\n"
"      setText('maccx',x.accSeen?x.ax:'--');\n"
"      setText('maccy',x.accSeen?x.ay:'--');\n"
"      setText('maccz',x.accSeen?x.az:'--');\n"
"    }\n"
"  }catch(e){\n"
"    $('hd_dot').className='dot bad';\n"
"    setText('hd_link','No Link');\n"
"  }\n"
"  busy=false;\n"
"}\n"
"\n"
"// ======================= Live Chart (45s @ 2 Hz) =========================\n"
"let chartTimer=null,chartSamples=[],chartT0=0,chartField='rpm';\n"
"const chartMaxPts=90;\n"
"function chartMeta(){const s=$('chartField');return{text:s.options[s.selectedIndex].text,unit:s.options[s.selectedIndex].dataset.unit};}\n"
"function chartStart(){\n"
"  if(chartTimer)chartStop(true);\n"
"  chartField=$('chartField').value;\n"
"  $('chartField').disabled=true;\n"
"  chartSamples=[];chartT0=Date.now();\n"
"  setText('chartStatus','Recording 0s / 45s');\n"
"  $('chartDl').disabled=true;\n"
"  chartTimer=setInterval(chartPoll,500);\n"
"  chartPoll();\n"
"}\n"
"async function chartPoll(){\n"
"  if(curTab!=='chart'){chartStop(true);return;}\n"
"  const el=(Date.now()-chartT0)/1000;\n"
"  if(el>=45||chartSamples.length>=chartMaxPts){chartStop(false);return;}\n"
"  try{\n"
"    const r=await fetch('/chart?f='+chartField,{cache:'no-store'});\n"
"    const j=await r.json();\n"
"    chartSamples.push({t:el,v:j.v/1000});\n"
"    setText('chartStatus','Recording '+el.toFixed(0)+'s / 45s ('+chartSamples.length+' pts)');\n"
"    chartDraw();\n"
"  }catch(e){}\n"
"}\n"
"function chartStop(silent){\n"
"  if(chartTimer){clearInterval(chartTimer);chartTimer=null;}\n"
"  fetch('/chartoff').catch(()=>{});\n"
"  if(!silent&&chartSamples.length) setText('chartStatus','Done \\u2014 '+chartSamples.length+' pts recorded');\n"
"  $('chartDl').disabled=chartSamples.length===0;\n"
"  $('chartField').disabled=false;\n"
"}\n"
"function chartDraw(){\n"
"  const c=$('chartCv');if(!c||!chartSamples.length)return;\n"
"  const dpr=window.devicePixelRatio||1,W=c.clientWidth||600,H=c.clientHeight||210;\n"
"  c.width=Math.round(W*dpr);c.height=Math.round(H*dpr);\n"
"  const g=c.getContext('2d');g.setTransform(dpr,0,0,dpr,0,0);g.clearRect(0,0,W,H);\n"
"  const vs=chartSamples.map(p=>p.v);\n"
"  let mn=Math.min(...vs),mx=Math.max(...vs);\n"
"  if(mx-mn<0.001){mx+=0.0005;mn-=0.0005;}\n"
"  const pad=(mx-mn)*0.15;mn-=pad;mx+=pad;\n"
"  const L=48,R=12,T=26,B=22,pw=W-L-R,ph=H-T-B;\n"
"  const X=i=>L+(chartSamples[i].t/45)*pw;\n"
"  const Y=v=>T+(1-(v-mn)/(mx-mn))*ph;\n"
"  g.strokeStyle='#e6eaee';g.lineWidth=1;g.fillStyle='#636c76';g.font='11px sans-serif';\n"
"  g.textAlign='right';g.textBaseline='middle';\n"
"  for(let k=0;k<=3;k++){\n"
"    const v=mn+(mx-mn)*k/3,y=Math.round(Y(v))+0.5;\n"
"    g.beginPath();g.moveTo(L,y);g.lineTo(W-R,y);g.stroke();\n"
"    g.fillText(v.toFixed(2),L-6,y);\n"
"  }\n"
"  g.textAlign='center';g.textBaseline='top';\n"
"  for(let s=0;s<=45;s+=15) g.fillText(s+'s',L+(s/45)*pw,T+ph+6);\n"
"  g.strokeStyle='#3f6655';g.lineWidth=2;g.lineJoin='round';g.beginPath();\n"
"  chartSamples.forEach((p,i)=>{i?g.lineTo(X(i),Y(p.v)):g.moveTo(X(i),Y(p.v));});\n"
"  g.stroke();\n"
"  const last=chartSamples[chartSamples.length-1];\n"
"  g.fillStyle='#9a6700';g.beginPath();g.arc(X(chartSamples.length-1),Y(last.v),4,0,6.283);g.fill();\n"
"  const m=chartMeta();\n"
"  g.fillStyle='#1e2329';g.font='bold 12px sans-serif';g.textAlign='left';g.textBaseline='top';\n"
"  g.fillText(m.text+': '+last.v.toFixed(2)+' '+m.unit,L,4);\n"
"}\n"
"function chartDownload(){\n"
"  const m=chartMeta();\n"
"  let csv='time_s,'+m.text+'_'+m.unit+'\\n';\n"
"  for(const p of chartSamples) csv+=p.t.toFixed(1)+','+p.v.toFixed(3)+'\\n';\n"
"  const a=document.createElement('a');\n"
"  a.href=URL.createObjectURL(new Blob([csv],{type:'text/csv'}));\n"
"  a.download='aobd_'+chartField+'.csv';a.click();\n"
"  setTimeout(()=>URL.revokeObjectURL(a.href),2000);\n"
"}\n"
"\n"
"// ======================= Offline Log (WROOM) =========================\n"
"(function(){\n"
"  const MODES=['UNKNOWN','S. ECO','ECO','DRIVE','SPORTS','WARP'];\n"
"  const COL=['#3f6655','#2f6db3','#b4372d','#b07d1b','#734eb8','#0d7d72'];\n"
"  const modeLevel=m=>m===8?1:m===3?2:m===2?3:m===1?4:m===6?5:0;\n"
"  const modeName=m=>({1:'SPORTS',2:'DRIVE',3:'ECO',6:'WARP',8:'S. ECO'})[m]||'UNKNOWN';\n"
"  const DBN='aobd_log_v2',MAXMEM=3600;\n"
"  let db=null,dbOk=false,ready=false,boot=null,lastSeq=0,S=[],rangeSec=900,polling=false;\n"
"  let dropped=0,lastAck=0,retries=0,total=0,writeFail=false;\n"
"\n"
"  function openDB(){\n"
"    return new Promise((res,rej)=>{\n"
"      if(!window.indexedDB){rej(new Error('IndexedDB not available'));return;}\n"
"      const rq=indexedDB.open(DBN,1);\n"
"      rq.onupgradeneeded=()=>{const d=rq.result;d.createObjectStore('samples',{keyPath:'id',autoIncrement:true});d.createObjectStore('meta');};\n"
"      rq.onsuccess=()=>res(rq.result);\n"
"      rq.onerror=()=>rej(rq.error);\n"
"      rq.onblocked=()=>rej(new Error('IndexedDB blocked'));\n"
"    });\n"
"  }\n"
"  function txDone(tx){return new Promise((res,rej)=>{tx.oncomplete=()=>res();tx.onerror=()=>rej(tx.error||new Error('tx error'));tx.onabort=()=>rej(tx.error||new Error('tx aborted'));});}\n"
"  function mkTx(stores,mode){try{return db.transaction(stores,mode,{durability:'strict'});}catch(e){return db.transaction(stores,mode);}}\n"
"  function metaObj(){return {boot:boot,lastSeq:lastSeq,lastAck:lastAck,dropped:dropped};}\n"
"  async function saveMeta(){if(!dbOk)return;try{const tx=mkTx(['meta'],'readwrite');tx.objectStore('meta').put(metaObj(),'state');await txDone(tx);}catch(e){}}\n"
"  async function commitBatch(rows,meta){const tx=mkTx(['samples','meta'],'readwrite');const st=tx.objectStore('samples');for(const r of rows)st.add(r);tx.objectStore('meta').put(meta,'state');await txDone(tx);}\n"
"  async function loadState(){\n"
"    db=await openDB();\n"
"    const tx=db.transaction(['samples','meta'],'readonly');\n"
"    const mreq=tx.objectStore('meta').get('state');\n"
"    const creq=tx.objectStore('samples').count();\n"
"    const rows=[];\n"
"    const cur=tx.objectStore('samples').openCursor(null,'prev');\n"
"    cur.onsuccess=()=>{const c=cur.result;if(c&&rows.length<MAXMEM){rows.push(c.value);c.continue();}};\n"
"    await txDone(tx);\n"
"    const m=mreq.result;\n"
"    if(m){boot=m.boot;lastSeq=m.lastSeq>>>0;lastAck=m.lastAck>>>0;dropped=m.dropped||0;}\n"
"    total=creq.result||0;\n"
"    rows.reverse();\n"
"    S=rows.map(r=>[r.t,r.v,r.soc||0,r.temp,r.range,r.mode,r.cur||0,r.rpm||0,r.odo||0]);\n"
"  }\n"
"\n"
"  function stat(txt,ok){const e=$('lkstat');if(!e)return;e.textContent=txt;e.className='mv '+(ok?'c-ok':'c-dim');}\n"
"  function linkInfo(){\n"
"    setText('lkcount',dbOk?total:S.length);\n"
"    setText('lkack',lastAck?('#'+lastAck):'--');\n"
"    setText('lkdrop',dropped);\n"
"    setText('lkretry',retries);\n"
"    const e=$('lkstore');\n"
"    e.textContent=!dbOk?'Memory only':writeFail?'Write failing':'IndexedDB \\u2713';\n"
"    e.className='mv '+((dbOk&&!writeFail)?'c-ok':'c-bad');\n"
"    const w=$('offWarn');\n"
"    if(!dbOk){w.style.display='block';w.textContent='WARNING: phone storage is unavailable (private/blocked mode). Data is in memory only and is not acknowledged on the ESP32 (~1 hour buffer). Open in a normal tab or export CSV regularly.';}\n"
"    else if(writeFail){w.style.display='block';w.textContent='WARNING: saving to phone storage is failing (full or blocked). Nothing is acknowledged; download CSV and clear phone data to free space.';}\n"
"    else w.style.display='none';\n"
"  }\n"
"\n"
"  const p2=n=>(n<10?'0':'')+n;\n"
"  function fmtFull(t){const d=new Date(t*1000);return d.getFullYear()+'-'+p2(d.getMonth()+1)+'-'+p2(d.getDate())+' '+p2(d.getHours())+':'+p2(d.getMinutes())+':'+p2(d.getSeconds());}\n"
"  function csvRow(t,dev,b,seq,v,soc,temp,rg,mode,cur,rpm,odo){return fmtFull(t)+','+t+','+dev+','+b+','+seq+','+(v/100).toFixed(2)+','+(soc/100).toFixed(2)+','+temp+','+rg+','+mode+','+modeName(mode)+','+((cur||0)/10).toFixed(1)+','+rpm+','+(odo/1000).toFixed(1);}\n"
"  async function exportCSV(){\n"
"    const btn=$('btn_csv');btn.disabled=true;\n"
"    try{\n"
"      const lines=['timestamp_local,unix_time_s,device_uptime_s,boot_id,seq,voltage_V,soc_percent,motor_temp_C,range_km,mode_code,mode,motor_current_A,motor_rpm,odometer_km'];\n"
"      if(dbOk){\n"
"        const tx=db.transaction('samples','readonly');\n"
"        const rq=tx.objectStore('samples').openCursor();\n"
"        rq.onsuccess=()=>{const c=rq.result;if(c){const r=c.value;lines.push(csvRow(r.t,r.dev,r.boot,r.seq,r.v,r.soc,r.temp,r.range,r.mode,r.cur,r.rpm,r.odo));c.continue();}};\n"
"        await txDone(tx);\n"
"      }else{for(const e of S)lines.push(csvRow(e[0],'','','',e[1],e[2],e[3],e[4],e[5],e[6],e[7],e[8]));}\n"
"      if(lines.length<2){alert('No data to export yet.');return;}\n"
"      const blob=new Blob(['\\uFEFF'+lines.join('\\r\\n')+'\\r\\n'],{type:'text/csv;charset=utf-8'});\n"
"      const url=URL.createObjectURL(blob);\n"
"      const d=new Date();\n"
"      const name='aobd_log_'+d.getFullYear()+p2(d.getMonth()+1)+p2(d.getDate())+'_'+p2(d.getHours())+p2(d.getMinutes())+p2(d.getSeconds())+'.csv';\n"
"      const a=document.createElement('a');a.href=url;a.download=name;a.style.display='none';document.body.appendChild(a);a.click();\n"
"      setTimeout(()=>{URL.revokeObjectURL(url);a.remove();},10000);\n"
"    }catch(e){alert('Export failed: '+(e&&e.message?e.message:e));}\n"
"    finally{btn.disabled=false;}\n"
"  }\n"
"  async function clearData(){\n"
"    if(!confirm('Delete ALL saved log data from this phone? Download the CSV first if you want to keep it.'))return;\n"
"    try{\n"
"      if(dbOk){const tx=mkTx(['samples'],'readwrite');tx.objectStore('samples').clear();await txDone(tx);}\n"
"      S=[];total=0;dropped=0;retries=0;\n"
"      await saveMeta();\n"
"      linkInfo();render();\n"
"    }catch(e){alert('Clear failed: '+(e&&e.message?e.message:e));}\n"
"  }\n"
"\n"
"  async function doAck(){\n"
"    const aj=await fj('/ack?seq='+lastSeq+'&boot='+boot);\n"
"    if(aj.ok&&aj.acked>=lastSeq){lastAck=aj.acked;await saveMeta();return true;}\n"
"    return false;\n"
"  }\n"
"  async function fj(u,ms){const c=new AbortController();const to=setTimeout(()=>c.abort(),ms||6000);try{const r=await fetch(u,{signal:c.signal,cache:'no-store'});return await r.json();}finally{clearTimeout(to);}}\n"
"\n"
"  async function poll(){\n"
"    if(polling||!ready)return;\n"
"    polling=true;let again=false;\n"
"    try{\n"
"      if(dbOk&&boot!==null&&lastSeq>lastAck){try{await doAck();}catch(e){}}\n"
"      const j=await fj('/log?since='+lastSeq,8000);\n"
"      if(boot!==null&&j.boot!==boot){\n"
"        boot=j.boot;lastSeq=0;lastAck=0;await saveMeta();\n"
"        stat('Device restarted',false);again=true;\n"
"      }else{\n"
"        boot=j.boot;\n"
"        const s=j.s;let cs=0,ok=(s.length===j.n);\n"
"        for(let i=0;i<s.length;i++){\n"
"          const e=s[i];\n"
"          cs=(cs+e[0]+e[1]+e[2]+e[3]+(e[4]&0xFFFF)+e[5]+e[6]+(e[7]&0xFFFF)+e[8]+e[9])>>>0;\n"
"          if(i>0&&e[0]!==s[i-1][0]+1)ok=false;\n"
"        }\n"
"        if(ok&&cs!==(j.cs>>>0))ok=false;\n"
"        if(ok&&j.n>0&&(s[0][0]!==j.first||s[s.length-1][0]!==j.last))ok=false;\n"
"        if(!ok){retries++;stat('Checksum retry',false);}\n"
"        else if(j.n>0){\n"
"          const nowAbs=Math.floor(Date.now()/1000);\n"
"          let prev=S.length?S[S.length-1][0]:0;\n"
"          const rows=[],mem=[];\n"
"          for(let i=0;i<s.length;i++){\n"
"            const e=s[i];\n"
"            let a=nowAbs-(j.now-e[1]);if(a<prev)a=prev;prev=a;\n"
"            rows.push({t:a,dev:e[1],boot:j.boot,seq:e[0],v:e[2],soc:e[3],temp:e[4],range:e[5],mode:e[6],cur:e[7],rpm:e[8],odo:e[9]});\n"
"            mem.push([a,e[2],e[3],e[4],e[5],e[6],e[7],e[8],e[9]]);\n"
"          }\n"
"          const gap=Math.max(0,s[0][0]-lastSeq-1);\n"
"          const newDropped=dropped+gap;\n"
"          let saved=true;\n"
"          if(dbOk){try{await commitBatch(rows,{boot:j.boot,lastSeq:j.last,lastAck:lastAck,dropped:newDropped});}catch(e){saved=false;}}\n"
"          writeFail=!saved;\n"
"          if(!saved){stat('Storage write failed',false);}\n"
"          else{\n"
"            for(const m of mem)S.push(m);\n"
"            if(S.length>MAXMEM)S.splice(0,S.length-MAXMEM);\n"
"            total+=rows.length;lastSeq=j.last;dropped=newDropped;\n"
"            if(dbOk){let acked=false;try{acked=await doAck();}catch(e){}stat(acked?'Verified \\u2713':'Ack pending',acked);}\n"
"            else{stat('Memory only',false);}\n"
"            if(j.n>=j.max)again=true;\n"
"          }\n"
"        }else{\n"
"          if(j.oldest-1>lastSeq){dropped+=j.oldest-1-lastSeq;lastSeq=j.oldest-1;await saveMeta();}\n"
"          const synced=!!(dbOk?lastAck:lastSeq);\n"
"          stat(synced?'Up to date \\u2713':'Waiting...',synced);\n"
"        }\n"
"      }\n"
"      linkInfo();render();\n"
"    }catch(e){stat('Link error',false);}\n"
"    finally{polling=false;if(again)setTimeout(poll,50);}\n"
"  }\n"
"\n"
"  function fmtClock(t,sec){const d=new Date(t*1000);return p2(d.getHours())+':'+p2(d.getMinutes())+(sec?':'+p2(d.getSeconds()):'');}\n"
"  function offChart(id,series,opt){\n"
"    opt=opt||{};\n"
"    const cv=$(id);if(!cv)return;\n"
"    const dpr=window.devicePixelRatio||1,w=cv.clientWidth,h=cv.clientHeight;\n"
"    if(!w||!h)return;\n"
"    cv.width=Math.round(w*dpr);cv.height=Math.round(h*dpr);\n"
"    const c=cv.getContext('2d');c.setTransform(dpr,0,0,dpr,0,0);c.clearRect(0,0,w,h);\n"
"    c.font='11px sans-serif';\n"
"    const L=opt.levels?58:38,R=12,T=10,B=20,pw=w-L-R,ph=h-T-B;\n"
"    let t0=Infinity,t1=-Infinity,any=false;\n"
"    for(const s of series)for(const p of s.pts){any=true;if(p[0]<t0)t0=p[0];if(p[0]>t1)t1=p[0];}\n"
"    if(!any){c.fillStyle='#8c959f';c.textAlign='center';c.textBaseline='middle';c.fillText('Waiting for data...',w/2,h/2);return;}\n"
"    if(t1-t0<10)t0=t1-10;\n"
"    for(const s of series){\n"
"      if(opt.levels){s.ymin=-0.5;s.ymax=opt.levels.length-0.5;continue;}\n"
"      let lo=Infinity,hi=-Infinity;\n"
"      for(const p of s.pts){if(p[1]<lo)lo=p[1];if(p[1]>hi)hi=p[1];}\n"
"      if(!isFinite(lo)){lo=0;hi=1;}\n"
"      const ms=s.minSpan||0.001;\n"
"      if(hi-lo<ms){const m=(hi+lo)/2;lo=m-ms/2;hi=m+ms/2;}\n"
"      const pad=(hi-lo)*0.1;s.ymin=lo-pad;s.ymax=hi+pad;if(s.floor0&&s.ymin<0)s.ymin=0;\n"
"    }\n"
"    const X=t=>L+(t-t0)/(t1-t0)*pw,Y=(s,v)=>T+(1-(v-s.ymin)/(s.ymax-s.ymin))*ph;\n"
"    c.strokeStyle='#e6eaee';c.fillStyle='#636c76';c.lineWidth=1;\n"
"    if(opt.levels){c.textAlign='right';c.textBaseline='middle';for(let i=0;i<opt.levels.length;i++){const y=Math.round(Y(series[0],i))+0.5;c.beginPath();c.moveTo(L,y);c.lineTo(L+pw,y);c.stroke();c.fillText(opt.levels[i],L-6,y);}}\n"
"    else for(let i=0;i<=4;i++){const y=Math.round(T+ph*i/4)+0.5;c.beginPath();c.moveTo(L,y);c.lineTo(L+pw,y);c.stroke();}\n"
"    c.textBaseline='top';\n"
"    for(let i=0;i<=4;i++){c.textAlign=i===0?'left':i===4?'right':'center';c.fillText(fmtClock(t0+(t1-t0)*i/4,(t1-t0)<=900),L+pw*i/4,T+ph+6);}\n"
"    for(const s of series){\n"
"      c.strokeStyle=s.color;c.lineWidth=2;c.lineJoin='round';c.beginPath();\n"
"      let prev=null;\n"
"      for(const p of s.pts){const x=X(p[0]),y=Y(s,p[1]);if(prev===null||p[0]-prev[0]>10)c.moveTo(x,y);else if(opt.step){c.lineTo(x,Y(s,prev[1]));c.lineTo(x,y);}else c.lineTo(x,y);prev=p;}\n"
"      c.stroke();\n"
"      const lp=s.pts[s.pts.length-1];\n"
"      if(lp){c.fillStyle=s.color;c.beginPath();c.arc(X(lp[0]),Y(s,lp[1]),3,0,Math.PI*2);c.fill();}\n"
"    }\n"
"  }\n"
"  function seriesStat(id,series){\n"
"    const el=$(id);if(!el)return;\n"
"    if(!series.length||!series[0].pts.length){el.textContent='--';return;}\n"
"    el.innerHTML=series.map(s=>{let lo=Infinity,hi=-Infinity;for(const p of s.pts){if(p[1]<lo)lo=p[1];if(p[1]>hi)hi=p[1];}const nw=s.pts[s.pts.length-1][1];\n"
"      return '<span style=\"color:'+s.color+';font-weight:700\">'+s.label+'</span> '+nw.toFixed(s.dec)+s.unit+' <span style=\"color:#8c959f\">['+lo.toFixed(s.dec)+'&ndash;'+hi.toFixed(s.dec)+']</span>';}).join(' &nbsp;|&nbsp; ');\n"
"  }\n"
"  function render(){\n"
"    if(curTab!=='chart'||curSub!=='off')return;\n"
"    const n=S.length;let i=0;\n"
"    if(n){const from=S[n-1][0]-rangeSec;i=n-1;while(i>0&&S[i-1][0]>=from)i--;}\n"
"    const col=k=>{const a=[];for(let j=i;j<n;j++)a.push([S[j][0],S[j][k]]);return a;};\n"
"    const bat=[{label:'Voltage',unit:' V',dec:2,minSpan:1,color:COL[1],pts:col(1).map(p=>[p[0],p[1]/100])},\n"
"               {label:'SoC',unit:' %',dec:2,minSpan:5,color:COL[0],pts:col(2).map(p=>[p[0],p[1]/100])}];\n"
"    const mot=[{label:'Motor Temp',unit:' \\u00B0C',dec:0,minSpan:10,color:COL[2],pts:col(3)},\n"
"               {label:'Motor I',unit:' A',dec:1,minSpan:10,color:COL[3],pts:col(6).map(p=>[p[0],(p[1]||0)/10])},\n"
"               {label:'RPM',unit:' rpm',dec:0,minSpan:500,floor0:true,color:COL[4],pts:col(7)}];\n"
"    const dist=[{label:'Range',unit:' km',dec:0,minSpan:10,floor0:true,color:COL[0],pts:col(4)},\n"
"                {label:'Odo',unit:' km',dec:1,minSpan:1,floor0:true,color:COL[5],pts:col(8).map(p=>[p[0],p[1]/1000])}];\n"
"    const mode=[{label:'Ride Mode',unit:'',dec:0,color:COL[5],pts:col(5).map(p=>[p[0],modeLevel(p[1])])}];\n"
"    offChart('ch_bat',bat,{});\n"
"    offChart('ch_mot',mot,{});\n"
"    offChart('ch_dist',dist,{});\n"
"    offChart('ch_mode',mode,{levels:MODES,step:true});\n"
"    seriesStat('st_bat',bat);\n"
"    seriesStat('st_mot',mot);\n"
"    seriesStat('st_dist',dist);\n"
"    const mp=mode[0].pts;\n"
"    if(mp.length){let ch=0;for(let j=1;j<mp.length;j++)if(mp[j][1]!==mp[j-1][1])ch++;$('st_mode').innerHTML='<span style=\"color:'+COL[5]+';font-weight:700\">Ride Mode</span> '+MODES[mp[mp.length-1][1]]+' &middot; Changes: '+ch;}\n"
"    else $('st_mode').textContent='--';\n"
"  }\n"
"\n"
"  window.offOpen=()=>{linkInfo();poll();render();};\n"
"  window.offRange=function(sec){rangeSec=sec;[300,900,3600].forEach(k=>$('rb_'+k).classList.toggle('active',k===sec));render();};\n"
"  window.offExportCSV=exportCSV;\n"
"  window.offClearData=clearData;\n"
"  window.addEventListener('resize',render);\n"
"  document.addEventListener('visibilitychange',function(){if(!document.hidden)poll();});\n"
"\n"
"  async function init(){\n"
"    try{await loadState();dbOk=true;}catch(e){dbOk=false;db=null;}\n"
"    ready=true;\n"
"    linkInfo();\n"
"    stat(dbOk?'Starting...':'Memory only',false);\n"
"    poll();\n"
"    setInterval(poll,4500);\n"
"  }\n"
"  if(document.readyState==='loading') document.addEventListener('DOMContentLoaded',init); else init();\n"
"})();\n"
"\n"
"\n"
"// ======================= OTA firmware update ==============================\n"
"function otaReset(){\n"
"  $('fwFile').value='';\n"
"  $('fwBar').style.width='0%';\n"
"  const s=$('fwStatus'); s.textContent='Idle.'; s.className='cs';\n"
"}\n"
"function otaUpload(){\n"
"  const f=$('fwFile').files[0];\n"
"  const s=$('fwStatus');\n"
"  if(!f){ s.textContent='Choose a .bin file first.'; s.className='cs c-warn'; return; }\n"
"  if(!/\\.bin$/i.test(f.name)){ s.textContent='Please choose a .bin file.'; s.className='cs c-warn'; return; }\n"
"  const want='WROOM'.toLowerCase();\n"
"  if(f.name.toLowerCase().indexOf(want)<0){\n"
"    s.textContent='Wrong board: this is the '+want.toUpperCase()+' build, but \"'+f.name+'\" does not contain \"'+want+'\". Upload the matching app-only .bin.';\n"
"    s.className='cs c-bad'; return;\n"
"  }\n"
"  if(f.size>1300000){\n"
"    s.textContent='That file is '+(f.size/1048576).toFixed(2)+' MB - too large. Use the app-only .bin, not the 4 MB full-flash image.';\n"
"    s.className='cs c-bad'; return;\n"
"  }\n"
"  if(!confirm('Flash '+f.name+' ('+(f.size/1024).toFixed(0)+' KB) to this device? It will reboot.')) return;\n"
"  otaBusy=true;\n"
"  $('fwBtn').disabled=true;\n"
"  $('fwBar').style.width='0%';\n"
"  s.textContent='Starting...'; s.className='cs';\n"
"  const x=new XMLHttpRequest();\n"
"  let pct=0;\n"
"  x.open('POST','/update');\n"
"  x.upload.onprogress=function(e){\n"
"    if(!e.lengthComputable)return;\n"
"    pct=Math.round(e.loaded/e.total*100);\n"
"    $('fwBar').style.width=pct+'%';\n"
"    s.textContent=pct<100?('Uploading '+pct+'%'):'Writing to flash...';\n"
"  };\n"
"  x.onload=function(){\n"
"    otaBusy=false;\n"
"    if(x.status===200){\n"
"      $('fwBar').style.width='100%';\n"
"      s.textContent='Flashed. Rebooting...'; s.className='cs c-ok';\n"
"      waitForReboot();\n"
"    }else{\n"
"      $('fwBtn').disabled=false;\n"
"      s.textContent='Update failed: '+(x.responseText||('HTTP '+x.status)); s.className='cs c-bad';\n"
"    }\n"
"  };\n"
"  x.onerror=function(){\n"
"    otaBusy=false;\n"
"    if(pct>=100){ s.textContent='Flashed. Rebooting...'; s.className='cs c-ok'; waitForReboot(); }\n"
"    else { $('fwBtn').disabled=false; s.textContent='Upload error. Is the device still connected?'; s.className='cs c-bad'; }\n"
"  };\n"
"  const fd=new FormData(); fd.append('firmware',f);\n"
"  x.send(fd);\n"
"}\n"
"let rebootTimer=null;\n"
"function waitForReboot(){\n"
"  const s=$('fwStatus');\n"
"  let tries=0;\n"
"  if(rebootTimer)clearInterval(rebootTimer);\n"
"  rebootTimer=setInterval(function(){\n"
"    tries++;\n"
"    fetch('/',{cache:'no-store'}).then(function(r){\n"
"      if(r&&r.ok){ clearInterval(rebootTimer); rebootTimer=null; s.textContent='Back online. Reloading...'; setTimeout(function(){location.reload();},400); }\n"
"    }).catch(function(){});\n"
"    if(tries>40){ clearInterval(rebootTimer); rebootTimer=null; s.textContent='Still rebooting. Reload the page in a few seconds.'; }\n"
"  },1500);\n"
"}\n"
"\n"
"setInterval(updateAll,1000);\n"
"window.onload=function(){showTab('bms');};\n"
"</script>\n"
"</body>\n"
"</html>\n"
"";

void handleRoot(){ server.send_P(200, "text/html", htmlPage); }
char jsonBuf[512];
bool fillData(const Telemetry &t){
  const int32_t amb=t.ambientTemp, ambMag=amb<0?-amb:amb;
  const char *ambSign=amb<0?"-":"";
  int n=snprintf(jsonBuf,sizeof(jsonBuf),
    "{\"soc\":%d.%02d,\"soh\":%d.%02d,\"bdelta\":%d.%02d,\"volt\":%d.%02d,\"imb\":%d.%04d,\"rpm\":%d,\"mode\":\"%s\",\"range\":%d,\"fbrake\":%s,\"rbrake\":%s,\"hbeam\":%s,\"start\":%s,\"kill\":%s,\"storage\":%s,\"horn\":%s,\"indl\":%s,\"indr\":%s,\"indc\":%s,\"key\":%s,\"stand\":%s,\"dfan\":%s,\"feco\":%s,\"seco\":%s,\"hum\":%d.%02d,\"amb\":%s%d.%02d,\"seat\":%s}",
    t.soc/100,abs(t.soc%100), t.soh/100,abs(t.soh%100), t.deltaSoc/100,abs(t.deltaSoc%100),
    t.voltage/100,abs(t.voltage%100), t.imbalance/10000,abs(t.imbalance%10000),
    t.rpm,driveModeName(t.driveMode),t.rangeKm,
    t.frontBrake?"true":"false",t.rearBrake?"true":"false",t.highBeam?"true":"false",t.startSwitch?"true":"false",
    t.killSwitch?"true":"false",t.storageSwitch?"true":"false",t.horn?"true":"false",
    t.indicatorLeftSide?"true":"false",t.indicatorRightSide?"true":"false",t.indicatorCenterSide?"true":"false",t.keyOn?"true":"false",t.sideStand?"true":"false",
    t.displayFan?"true":"false",t.forcedEco?"true":"false",t.smartEco?"true":"false",
    t.humidity/100,abs(t.humidity%100),ambSign,(int)(ambMag/100),abs((int)(ambMag%100)),t.seatLock?"true":"false");
  return !(n<0||n>=(int)sizeof(jsonBuf));
}
void handleData(){
  xSemaphoreTake(mtx, portMAX_DELAY);
  Telemetry t = snap;
  xSemaphoreGive(mtx);
  if(!fillData(t)){server.send(500,"application/json","{}");return;}
  server.send(200,"application/json",jsonBuf);
}

char cellBuf[640];
bool fillCells(const Telemetry &t){
  char *p=cellBuf; int rem=sizeof(cellBuf);
  int n=snprintf(p,rem,"{\"v\":["); if(n<0||n>=rem)return false; p+=n; rem-=n;
  for(int i=0;i<14;i++){ n=snprintf(p,rem,"%d.%04d%s",t.cellV[i]/10000,abs(t.cellV[i]%10000),i<13?",":""); if(n<0||n>=rem)return false; p+=n; rem-=n; }
  n=snprintf(p,rem,"],\"h\":["); if(n<0||n>=rem)return false; p+=n; rem-=n;
  for(int i=0;i<14;i++){ n=snprintf(p,rem,"%d%s",t.cellSoh[i],i<13?",":""); if(n<0||n>=rem)return false; p+=n; rem-=n; }
  n=snprintf(p,rem,"],\"s\":["); if(n<0||n>=rem)return false; p+=n; rem-=n;
  for(int i=0;i<14;i++){ n=snprintf(p,rem,"%u%s",t.cellSoc[i],i<13?",":""); if(n<0||n>=rem)return false; p+=n; rem-=n; }
  n=snprintf(p,rem,"],\"maxS\":%d.%02d,\"minS\":%d.%02d}",t.maxCellSoh/100,abs(t.maxCellSoh%100),t.minCellSoh/100,abs(t.minCellSoh%100)); if(n<0||n>=rem)return false;
  return true;
}
void handleCells(){
  xSemaphoreTake(mtx, portMAX_DELAY);
  Telemetry t = snap;
  xSemaphoreGive(mtx);
  if(!fillCells(t)){server.send(500,"application/json","{}");return;}
  server.send(200,"application/json",cellBuf);
}

char chargerBuf[384];
bool fillCharger(const Telemetry &t){
  const int32_t motorI=t.motorI;
  const int32_t motorMag=motorI<0?-motorI:motorI;
  const char *motorSign=motorI<0?"-":"";
  const uint64_t powerProduct=(uint64_t)t.chargerOV*(uint64_t)t.chargerOI;
  const uint32_t wattsWhole=(uint32_t)(powerProduct/1000000ULL);
  const unsigned wattsFrac=(unsigned)((powerProduct%1000000ULL)/10000ULL);
  int n=snprintf(chargerBuf,sizeof(chargerBuf),
    "{\"coutv\":%d.%03d,\"couti\":%d.%03d,\"cinv\":%d.%03d,\"mbi\":%s%d.%01d,\"mt\":%d,\"bal\":%d,\"watts\":%u.%02u,\"fan1\":%d,\"fan2\":%d,\"cconnected\":%s,\"seat\":%s,\"clock1\":%s,\"clock2\":%s,\"ctemp\":%d,\"thro\":%d,\"thr1\":%d,\"thr3\":%d,\"pdu\":%d.%03d}",
    (int)(t.chargerOV/1000),abs((int)(t.chargerOV%1000)),
    (int)(t.chargerOI/1000),abs((int)(t.chargerOI%1000)),
    (int)(t.chargerIV/1000),abs((int)(t.chargerIV%1000)),
    motorSign,(int)(motorMag/10),abs((int)(motorMag%10)),
    (int)t.motorTemp, t.balancing, wattsWhole, wattsFrac,
    t.chargerFan1, t.chargerFan2,
    t.chargerConnected?"true":"false",t.seatLock?"true":"false",t.chargerLock1?"true":"false",t.chargerLock2?"true":"false",
    (int)t.controllerTemp,(int)t.throttleOut,(int)t.throttle1,(int)t.throttle3,(int)(t.pduVoltage/1000),abs((int)(t.pduVoltage%1000)));
  if(n<0||n>=(int)sizeof(chargerBuf))return false;
  return true;
}
void handleCharger(){
  xSemaphoreTake(mtx, portMAX_DELAY);
  Telemetry t = snap;
  xSemaphoreGive(mtx);
  if(!fillCharger(t)){server.send(500,"application/json","{}");return;}
  server.send(200,"application/json",chargerBuf);
}

char extraBuf[2048];
#define EXTRA_APPEND(...) do{ n=snprintf(p,rem,__VA_ARGS__); if(n<0||n>=rem)return false; p+=n; rem-=n; }while(0)
bool fillExtra(const Telemetry &t){
  char bin[16]; int bi=0;
  char vin[18]; int vi=0;
  for(int i=0;i<17;i++){ char c=t.vin[i]; if(!c)break; vin[vi++]=((c>='0'&&c<='9')||(c>='A'&&c<='Z')||(c>='a'&&c<='z'))?c:'?'; }
  vin[vi]=0;
  char sid[9]; int si=0;
  for(int i=0;i<8;i++){ char c=t.scooterId[i]; if(!c)break; sid[si++]=((c>='0'&&c<='9')||(c>='A'&&c<='Z')||(c>='a'&&c<='z'))?c:'?'; }
  sid[si]=0;
  for(int i=0;i<14;i++){ char c=t.binId[i]; if(!c)break; bin[bi++]=((c>='0'&&c<='9')||(c>='A'&&c<='Z')||(c>='a'&&c<='z'))?c:'?'; }
  bin[bi]=0;
  char *p=extraBuf; int rem=sizeof(extraBuf); int n;
  EXTRA_APPEND("{\"ct\":[%d,%d,%d,%d,%d],\"die\":%d,\"ci\":%d,\"eft\":%d,\"eci\":%d,\"sr\":%d,",
    t.cellTemp[0],t.cellTemp[1],t.cellTemp[2],t.cellTemp[3],t.cellTemp[4],
    t.afeDieTemp,t.packCurrent,t.eftTemp,t.eciTemp,t.senseTemp);
  EXTRA_APPEND("\"dd\":%u,\"dc\":%u,\"dr\":%u,\"dl\":%u,\"cr\":%u,\"crl\":%u,\"cpq\":%d,",
    t.deratedDsgI,t.deratedChgI,t.deratedRegenI,t.dsgLimTemp,t.chgCellRule,t.chgCmdRateLtd,t.chgPostQuant);
  EXTRA_APPEND("\"soe\":%u,\"sekf\":%u,\"msoc\":%u,\"minsoc\":%u,\"v1\":%d,\"v2\":%d,",
    t.soe,t.socEkf,t.maxSoc,t.minSocEst,t.minV1Est,t.minV2Est);
  EXTRA_APPEND("\"odo\":%lu,\"bhw\":%u,\"bfw\":[%u,%u,%u],\"cfw\":[%u,%u,%u],\"gfw\":[%u,%u,%u],\"mfw\":[%u,%u,%u],\"bin\":\"%s\",",
    (unsigned long)t.odometer,t.bmsHwVer,
    t.bmsFw[0],t.bmsFw[1],t.bmsFw[2],t.bodyFw[0],t.bodyFw[1],t.bodyFw[2],
    t.gtwFw[0],t.gtwFw[1],t.gtwFw[2],t.motorFw[0],t.motorFw[1],t.motorFw[2],bin);
  EXTRA_APPEND("\"bup\":%llu,\"roll\":%d,\"pitch\":%d,\"yaw\":%d,\"orient\":%u,\"flt\":%lu,\"fltSeen\":%s,"
    "\"vin\":\"%s\",\"sid\":\"%s\",\"bmsup\":%llu,\"bmsUpSeen\":%s,\"diagage\":%ld,"
    "\"ax\":%d,\"ay\":%d,\"az\":%d,\"accSeen\":%s,\"nav\":%u,"
    "\"pka\":%u,\"pkb\":%u,\"parkSeen\":%s,"
    "\"btref\":%u,\"vref2\":%u,\"vref3\":%u,\"mosv\":%u,\"afev\":%u,\"bdiagSeen\":%s,"
    "\"cmode\":%u,\"cuid\":%lu,\"cack\":%u,\"cnack\":%u,\"chfw\":%u,\"ciref\":%u,\"cdocv\":%u,\"cstop\":%u,\"csoclim\":%d,\"chaSeen\":%s,"
    "\"mcut\":%d,\"mcrpm\":%ld,\"motorSeen\":%s}",
    (unsigned long long)t.moduleUptime,(int)t.imuRoll,(int)t.imuPitch,(int)t.imuYaw,
    (unsigned)t.imuOrient,(unsigned long)t.faultBits,t.faultsSeen?"true":"false",
    vin,sid,(unsigned long long)t.bmsUptime,t.bmsUpSeen?"true":"false",
    t.lastDiagMs?(long)(millis()-t.lastDiagMs):-1L,
    (int)t.imuAccX,(int)t.imuAccY,(int)t.imuAccZ,t.accSeen?"true":"false",(unsigned)t.navJoystick,
    (unsigned)t.parkAssistA,(unsigned)t.parkAssistB,t.parkSeen?"true":"false",
    t.boardTempRefV,t.vref2,t.vref3,t.mosfetPwrV,t.afeVreg,t.bdiagSeen?"true":"false",
    (unsigned)t.chaMode,(unsigned long)t.chaUID,(unsigned)t.chaAckNack,(unsigned)t.chaNackReason,
    (unsigned)t.chaFWVer,(unsigned)t.chaIref,(unsigned)t.chaDoCV,(unsigned)t.chaStopCharging,
    (int)(t.chgSocLimit*100.0f),t.chaSeen?"true":"false",
    (int)t.motorMcuTemp,(long)t.mcRpm,t.motorSeen?"true":"false");
  return true;
}
void handleExtra(){
  xSemaphoreTake(mtx, portMAX_DELAY);
  Telemetry t = snap;
  xSemaphoreGive(mtx);
  if(!fillExtra(t)){server.send(500,"application/json","{}");return;}
  server.send(200,"application/json",extraBuf);
}
void handleAll(){
  xSemaphoreTake(mtx, portMAX_DELAY);
  Telemetry t = snap;
  xSemaphoreGive(mtx);
  if(!fillData(t)||!fillCells(t)||!fillCharger(t)||!fillExtra(t)){server.send(500,"application/json","{}");return;}
  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.send(200,"application/json","");
  server.sendContent("{\"d\":"); server.sendContent(jsonBuf);
  server.sendContent(",\"c\":"); server.sendContent(cellBuf);
  server.sendContent(",\"ch\":"); server.sendContent(chargerBuf);
  server.sendContent(",\"x\":"); server.sendContent(extraBuf);
  server.sendContent("}");
  server.sendContent("");
}

char chartBuf[64];
uint16_t chartIdFor(const char *f){
  if(!strcmp(f,"soc")||!strcmp(f,"bal")) return 0x131;
  if(!strcmp(f,"soh")) return 0x14D;
  if(!strcmp(f,"bdelta")) return 0x13D;
  if(!strcmp(f,"volt")||!strcmp(f,"imb")) return 0x141;
  if(!strcmp(f,"rpm")) return 0x510;
  if(!strcmp(f,"range")) return 0x200;
  if(!strcmp(f,"coutv")||!strcmp(f,"couti")||!strcmp(f,"watts")) return 0x201;
  if(!strcmp(f,"cinv")) return 0x203;
  if(!strcmp(f,"mbi")||!strcmp(f,"mt")||!strcmp(f,"ctemp")) return 0x18c;
  if(!strcmp(f,"thro")||!strcmp(f,"thr1")||!strcmp(f,"thr3")) return 0x38c;
  if(!strcmp(f,"hum")||!strcmp(f,"amb")) return 0x140;
  if(!strcmp(f,"maxS")||!strcmp(f,"minS")) return 0x14D;
  if(!strcmp(f,"pdu")) return 0x102;
  if(!strcmp(f,"fan1")||!strcmp(f,"fan2")) return 0x208;
  if(!strcmp(f,"ct0")||!strcmp(f,"ct1")||!strcmp(f,"ct2")||!strcmp(f,"ct3")) return 0x136;
  if(!strcmp(f,"ct4")||!strcmp(f,"eft")||!strcmp(f,"eci")||!strcmp(f,"sr")) return 0x137;
  if(!strcmp(f,"die")||!strcmp(f,"ci")) return 0x135;
  if(!strcmp(f,"soe")) return 0x151;
  if(!strcmp(f,"sekf")) return 0x140;
  if(!strcmp(f,"msoc")) return 0x146;
  if(!strcmp(f,"minsoc")||!strcmp(f,"v1")||!strcmp(f,"v2")||!strcmp(f,"dl")) return 0x142;
  if(!strcmp(f,"dd")||!strcmp(f,"dc")||!strcmp(f,"dr")) return 0x139;
  if(!strcmp(f,"cr")||!strcmp(f,"crl")||!strcmp(f,"cpq")) return 0x148;
  if(!strcmp(f,"odo")) return 0x212;
  return 0;
}
void handleChart(){
  String f=server.arg("f");
  const char *fs=f.c_str();
  uint16_t id=chartIdFor(fs);
  if(id==0){ server.send(400,"application/json","{\"v\":0}"); return; }
  int32_t mv=0;
  xSemaphoreTake(mtx, portMAX_DELAY);
  if(!strcmp(fs,"soc")) mv=(int32_t)snap.soc*10;
  else if(!strcmp(fs,"soh")) mv=(int32_t)snap.soh*10;
  else if(!strcmp(fs,"bdelta")) mv=(int32_t)snap.deltaSoc*10;
  else if(!strcmp(fs,"volt")) mv=(int32_t)snap.voltage*10;
  else if(!strcmp(fs,"imb")) mv=(int32_t)snap.imbalance/10;
  else if(!strcmp(fs,"rpm")) mv=(int32_t)snap.rpm*1000;
  else if(!strcmp(fs,"range")) mv=(int32_t)snap.rangeKm*1000;
  else if(!strcmp(fs,"coutv")) mv=(int32_t)snap.chargerOV;
  else if(!strcmp(fs,"couti")) mv=(int32_t)snap.chargerOI;
  else if(!strcmp(fs,"cinv")) mv=(int32_t)snap.chargerIV;
  else if(!strcmp(fs,"watts")){ uint64_t pp=(uint64_t)snap.chargerOV*(uint64_t)snap.chargerOI; mv=(int32_t)(pp/1000ULL); }
  else if(!strcmp(fs,"mbi")) mv=(int32_t)snap.motorI*100;
  else if(!strcmp(fs,"mt")) mv=(int32_t)snap.motorTemp*1000;
  else if(!strcmp(fs,"ctemp")) mv=(int32_t)snap.controllerTemp*1000;
  else if(!strcmp(fs,"thro")) mv=(int32_t)snap.throttleOut*1000;
  else if(!strcmp(fs,"thr1")) mv=(int32_t)snap.throttle1*1000;
  else if(!strcmp(fs,"thr3")) mv=(int32_t)snap.throttle3*1000;
  else if(!strcmp(fs,"hum")) mv=(int32_t)snap.humidity*10;
  else if(!strcmp(fs,"amb")) mv=(int32_t)snap.ambientTemp*10;
  else if(!strcmp(fs,"maxS")) mv=(int32_t)snap.maxCellSoh*10;
  else if(!strcmp(fs,"minS")) mv=(int32_t)snap.minCellSoh*10;
  else if(!strcmp(fs,"pdu")) mv=(int32_t)snap.pduVoltage;
  else if(!strcmp(fs,"fan1")) mv=(int32_t)snap.chargerFan1*1000;
  else if(!strcmp(fs,"fan2")) mv=(int32_t)snap.chargerFan2*1000;
  else if(!strcmp(fs,"bal")) mv=(int32_t)snap.balancing*1000;
  else if(!strcmp(fs,"ct0")) mv=(int32_t)snap.cellTemp[0]*10;
  else if(!strcmp(fs,"ct1")) mv=(int32_t)snap.cellTemp[1]*10;
  else if(!strcmp(fs,"ct2")) mv=(int32_t)snap.cellTemp[2]*10;
  else if(!strcmp(fs,"ct3")) mv=(int32_t)snap.cellTemp[3]*10;
  else if(!strcmp(fs,"ct4")) mv=(int32_t)snap.cellTemp[4]*10;
  else if(!strcmp(fs,"die")) mv=(int32_t)snap.afeDieTemp*10;
  else if(!strcmp(fs,"eft")) mv=(int32_t)snap.eftTemp*10;
  else if(!strcmp(fs,"eci")) mv=(int32_t)snap.eciTemp*10;
  else if(!strcmp(fs,"sr")) mv=(int32_t)snap.senseTemp*10;
  else if(!strcmp(fs,"ci")) mv=(int32_t)snap.packCurrent*10;
  else if(!strcmp(fs,"dd")) mv=(int32_t)snap.deratedDsgI*10;
  else if(!strcmp(fs,"dc")) mv=(int32_t)snap.deratedChgI*10;
  else if(!strcmp(fs,"dr")) mv=(int32_t)snap.deratedRegenI*10;
  else if(!strcmp(fs,"dl")) mv=(int32_t)snap.dsgLimTemp*10;
  else if(!strcmp(fs,"cr")) mv=(int32_t)snap.chgCellRule*10;
  else if(!strcmp(fs,"crl")) mv=(int32_t)snap.chgCmdRateLtd*10;
  else if(!strcmp(fs,"cpq")) mv=(int32_t)snap.chgPostQuant*10;
  else if(!strcmp(fs,"soe")) mv=(int32_t)snap.soe*10;
  else if(!strcmp(fs,"sekf")) mv=(int32_t)snap.socEkf*10;
  else if(!strcmp(fs,"msoc")) mv=(int32_t)snap.maxSoc*10;
  else if(!strcmp(fs,"minsoc")) mv=(int32_t)snap.minSocEst*10;
  else if(!strcmp(fs,"v1")) mv=(int32_t)snap.minV1Est/10;
  else if(!strcmp(fs,"v2")) mv=(int32_t)snap.minV2Est/10;
  else if(!strcmp(fs,"odo")) mv=(int32_t)snap.odometer;
  xSemaphoreGive(mtx);
  chartOn=true; chartId=id; chartUntil=millis()+50000UL;
  snprintf(chartBuf,sizeof(chartBuf),"{\"v\":%d}",(int)mv);
  server.send(200,"application/json",chartBuf);
}
void handleChartOff(){
  chartOn=false;
  server.send(200,"application/json","{\"off\":1}");
}

// ---------------------------------------------------------------------------
// Offline log: 1 Hz ring buffer in RAM, deleted once the phone confirms it
// ---------------------------------------------------------------------------

// Oldest sequence number still held on the device. Samples <= logAcked have been
// confirmed by the phone and are deleted; samples older than LOG_CAP are overwritten.
static inline uint32_t logOldestSeq(){
  uint32_t lo = (logHead > LOG_CAP) ? logHead - LOG_CAP + 1 : 1;
  if (logAcked + 1 > lo) lo = logAcked + 1;
  return lo;
}

// Must match the checksum computed in the browser.
static inline uint32_t logSampleSum(uint32_t seq, const LogSample &e){
  return seq + e.t + (uint32_t)e.voltage + (uint32_t)e.soc + (uint32_t)(uint16_t)e.motorTemp
       + (uint32_t)e.range + (uint32_t)e.mode + (uint32_t)(uint16_t)e.motorI
       + (uint32_t)e.rpm + e.odo;
}

void logSampleTick(){
  unsigned long now = millis();
  if (now - lastLogSample < LOG_INTERVAL_MS) return;
  lastLogSample = now;

  const uint16_t v   = snap.voltage;
  const uint16_t sc  = snap.soc;
  const int16_t  mt  = snap.motorTemp;
  const int      rg  = snap.rangeKm;
  const int      dm  = snap.driveMode;
  const int16_t  mi  = snap.motorI;
  const int      rp  = snap.rpm;
  const uint32_t od  = snap.odometer;

  // NOTE: samples are logged even when voltage/other values are 0, so the
  // charts also show the periods when the vehicle / CAN bus was not alive.
  uint32_t seq = logHead + 1;
  LogSample &e = logBuf[seq % LOG_CAP];
  e.t         = (uint32_t)(now / 1000UL);
  e.voltage   = v;
  e.soc       = sc;
  e.motorTemp = mt;
  e.range     = (uint8_t)(rg < 0 ? 0 : (rg > 255 ? 255 : rg));
  e.mode      = (uint8_t)(dm < 0 ? 0 : (dm > 255 ? 255 : dm));
  e.motorI    = mi;
  e.rpm       = (uint16_t)(rp < 0 ? 0 : (rp > 65535 ? 65535 : rp));
  e.odo       = od;
  logHead     = seq;
}

// GET /log?since=N  -> samples with seq > N (max LOG_MAX_PER_REQ), with count + checksum
void handleLog(){
  uint32_t since = server.hasArg("since") ? (uint32_t)strtoul(server.arg("since").c_str(), NULL, 10) : 0;
  const uint32_t head   = logHead;
  const uint32_t oldest = logOldestSeq();

  uint32_t first = since + 1, dropped = 0, n = 0, last = 0, cs = 0;
  if (first < oldest) { dropped = oldest - first; first = oldest; }   // already delivered/deleted, or overwritten

  if (first <= head) {
    n = head - first + 1;
    if (n > LOG_MAX_PER_REQ) n = LOG_MAX_PER_REQ;
    last = first + n - 1;
    for (uint32_t s = first; s <= last; s++) cs += logSampleSum(s, logBuf[s % LOG_CAP]);
  } else {
    first = 0;                            // nothing new
  }

  server.sendHeader("Cache-Control", "no-store");
  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.send(200, "application/json", "");

  char out[1024];
  size_t p = 0;
  p += snprintf(out + p, sizeof(out) - p,
    "{\"boot\":%lu,\"now\":%lu,\"oldest\":%lu,\"head\":%lu,\"first\":%lu,\"last\":%lu,"
    "\"n\":%lu,\"max\":%d,\"cs\":%lu,\"dropped\":%lu,\"s\":[",
    (unsigned long)logBootId, (unsigned long)(millis() / 1000UL),
    (unsigned long)oldest, (unsigned long)head,
    (unsigned long)first, (unsigned long)last, (unsigned long)n,
    (int)LOG_MAX_PER_REQ, (unsigned long)cs, (unsigned long)dropped);

  for (uint32_t i = 0; i < n; i++) {
    if (p > sizeof(out) - 128) { out[p] = 0; server.sendContent(out); p = 0; }
    const uint32_t s = first + i;
    const LogSample &e = logBuf[s % LOG_CAP];
    p += snprintf(out + p, sizeof(out) - p, "%s[%lu,%lu,%u,%u,%d,%u,%u,%d,%u,%lu]",
                  i ? "," : "", (unsigned long)s, (unsigned long)e.t,
                  (unsigned)e.voltage, (unsigned)e.soc, (int)e.motorTemp,
                  (unsigned)e.range, (unsigned)e.mode, (int)e.motorI,
                  (unsigned)e.rpm, (unsigned long)e.odo);
  }
  p += snprintf(out + p, sizeof(out) - p, "]}");
  out[p] = 0;
  server.sendContent(out);
  server.sendContent("");                 // terminate chunked response

  if (n > 0 && last > logSent) logSent = last;
}

// GET /ack?seq=N&boot=B -> browser confirms it received & PERSISTED everything up to N.
char ackBuf[96];
void handleAck(){
  uint32_t seq  = server.hasArg("seq")  ? (uint32_t)strtoul(server.arg("seq").c_str(),  NULL, 10) : 0;
  uint32_t boot = server.hasArg("boot") ? (uint32_t)strtoul(server.arg("boot").c_str(), NULL, 10) : 0;
  bool ok = (boot == logBootId) && (seq <= logSent);   // only accept acks for data actually sent
  if (ok && seq > logAcked) logAcked = seq;            // advancing this deletes everything <= seq
  snprintf(ackBuf, sizeof(ackBuf), "{\"ok\":%d,\"acked\":%lu,\"head\":%lu}",
           ok ? 1 : 0, (unsigned long)logAcked, (unsigned long)logHead);
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", ackBuf);
}


// ---- OTA firmware update (browser upload) --------------------------------
// The default 4 MB partition table gives each OTA slot 1.25 MB. Keep the
// limit a little below the exact slot size so Update.end() always fits.
#define OTA_MAX_SIZE 1300000UL
static bool otaOk = false;
static bool otaFirstChunk = false;
static String otaErr;

void handleUpdateUpload(){
  HTTPUpload &up = server.upload();
  if(up.status == UPLOAD_FILE_START){
    otaOk = false;
    otaErr = "";
    otaFirstChunk = true;
    if(!Update.begin(UPDATE_SIZE_UNKNOWN)){
      otaErr = Update.errorString();
    }
  } else if(up.status == UPLOAD_FILE_WRITE){
    if(otaErr.length()) return;
    // totalSize is the bytes already written; currentSize is this chunk.
    if(up.totalSize + up.currentSize > OTA_MAX_SIZE){
      otaErr = "File is larger than the 1.25 MB OTA slot. Upload the app-only .bin, not the 4 MB full-flash image.";
      Update.abort();
      return;
    }
    if(otaFirstChunk && up.currentSize > 0){
      otaFirstChunk = false;
      if(up.buf[0] != 0xE9){
        otaErr = "Not an ESP32 firmware image (bad magic byte).";
        Update.abort();
        return;
      }
    }
    if(Update.write(up.buf, up.currentSize) != up.currentSize){
      otaErr = Update.errorString();
      Update.abort();
    }
  } else if(up.status == UPLOAD_FILE_END){
    if(otaErr.length()) return;
    if(up.totalSize > OTA_MAX_SIZE){
      otaErr = "File is larger than the 1.25 MB OTA slot.";
      Update.abort();
      return;
    }
    if(!Update.end(true)){ otaErr = Update.errorString(); }
    else { otaOk = true; }
  } else if(up.status == UPLOAD_FILE_ABORTED){
    Update.abort();
    otaErr = "Upload aborted.";
  }
}

void handleUpdateDone(){
  if(otaOk && !Update.hasError()){
    server.send(200, "text/plain", "OK");
    delay(400);
    ESP.restart();
  } else {
    String msg = otaErr.length() ? otaErr : String(Update.errorString());
    server.send(500, "text/plain", "FAIL: " + msg);
  }
}

void setupCAN(){
  pinMode(CAN_RX, INPUT_PULLUP);
  twai_general_config_t g = TWAI_GENERAL_CONFIG_DEFAULT((gpio_num_t)CAN_TX,(gpio_num_t)CAN_RX,TWAI_MODE_NORMAL);
  g.rx_queue_len=128; g.tx_queue_len=0;
  twai_timing_config_t t = TWAI_TIMING_CONFIG_500KBITS();
  twai_filter_config_t f = TWAI_FILTER_CONFIG_ACCEPT_ALL();
  ESP_ERROR_CHECK(twai_driver_install(&g,&t,&f));
  ESP_ERROR_CHECK(twai_start());
}

void IRAM_ATTR applyFrame(Telemetry &t, const twai_message_t &m){
  if(m.extd||m.rtr) return;
  if(chartOn){
    if((long)(millis()-chartUntil)>=0) chartOn=false;
    else if(m.identifier!=chartId) return;
  }
  const uint8_t *d=m.data;
  switch(m.identifier){
    case 0x131: if(m.data_length_code<6)return; t.soc=d[4]+(d[5]<<8); t.balancing=((d[2]>>4)|((d[3]&0x0F)<<4))&1; t.chargerConnected=((d[2]>>6)&1); break;
    case 0x14D: if(m.data_length_code<8)return; t.soh=d[4]+(d[5]<<8); t.maxCellSoh=d[4]+(d[5]<<8); t.minCellSoh=d[6]+(d[7]<<8); break;
    case 0x13D: if(m.data_length_code<6)return; t.deltaSoc=d[4]+(d[5]<<8); break;
    case 0x141: if(m.data_length_code<8)return; t.voltage=d[0]+(d[1]<<8); t.imbalance=d[2]+(d[3]<<8); break;
    case 0x200: if(m.data_length_code<8)return; t.rangeKm=d[6]; t.displayFan=((d[7]>>4)&1); break;
    case 0x510: if(m.data_length_code<4)return; { int16_t raw=(int16_t)(d[2]+(d[3]<<8)); t.rpm=raw*5/6; t.tcRpm=t.rpm; } break;
    case 0x101: if(m.data_length_code<5)return; t.driveMode=d[1]; t.smartEco=((d[3]>>6)&1); t.forcedEco=((d[4]>>2)&1); t.navJoystick=d[1]&0x07; break;
    case 0x102:
      if(m.data_length_code<8)return;
      t.pduVoltage=d[6]+(d[7]<<8);
      t.sideStand=(d[4]&1);
      t.frontBrake=((d[0]>>0)&1); t.rearBrake=((d[0]>>1)&1); t.highBeam=((d[0]>>2)&1);
      t.startSwitch=((d[0]>>4)&1); t.killSwitch=((d[0]>>5)&1); t.storageSwitch=((d[0]>>6)&1);
      t.horn=((d[1]>>1)&1); t.indicatorLeftSide=((d[2]>>0)&1); t.indicatorRightSide=((d[2]>>1)&1); t.indicatorCenterSide=((d[2]>>2)&1); t.keyOn=((d[4]>>3)&1);
      break;
    case 0x103:
      if(m.data_length_code<2)return;
      t.seatLock=((d[1]>>1)&1); t.chargerLock2=((d[1]>>2)&1); t.chargerLock1=((d[1]>>3)&1);
      break;
    case 0x208:
      if(m.data_length_code<4)return;
      t.chargerFan1=d[0]+(d[1]<<8); t.chargerFan2=d[2]+(d[3]<<8);
      break;
    case 0x132: if(m.data_length_code<8)return; t.cellV[0]=d[0]+(d[1]<<8); t.cellV[1]=d[2]+(d[3]<<8); t.cellV[2]=d[4]+(d[5]<<8); t.cellV[3]=d[6]+(d[7]<<8); break;
    case 0x133: if(m.data_length_code<8)return; t.cellV[4]=d[0]+(d[1]<<8); t.cellV[5]=d[2]+(d[3]<<8); t.cellV[6]=d[4]+(d[5]<<8); t.cellV[7]=d[6]+(d[7]<<8); break;
    case 0x134: if(m.data_length_code<8)return; t.cellV[8]=d[0]+(d[1]<<8); t.cellV[9]=d[2]+(d[3]<<8); t.cellV[10]=d[4]+(d[5]<<8); t.cellV[11]=d[6]+(d[7]<<8); break;
    case 0x135: if(m.data_length_code<4)return; t.cellV[12]=d[0]+(d[1]<<8); t.cellV[13]=d[2]+(d[3]<<8); if(m.data_length_code>=8){ t.afeDieTemp=(int16_t)(d[4]+(d[5]<<8)); t.packCurrent=(int16_t)(d[6]+(d[7]<<8)); } break;
    case 0x14e: if(m.data_length_code<8)return; t.cellSoh[0]=d[0]; t.cellSoh[1]=d[1]; t.cellSoh[2]=d[2]; t.cellSoh[3]=d[3]; t.cellSoh[4]=d[4]; t.cellSoh[5]=d[5]; t.cellSoh[6]=d[6]; t.cellSoh[7]=d[7]; break;
    case 0x14f: if(m.data_length_code<6)return; t.cellSoh[8]=d[0]; t.cellSoh[9]=d[1]; t.cellSoh[10]=d[2]; t.cellSoh[11]=d[3]; t.cellSoh[12]=d[4]; t.cellSoh[13]=d[5]; break;
    case 0x136: if(m.data_length_code<8)return; for(int i=0;i<4;i++) t.cellTemp[i]=(int16_t)(d[i*2]+(d[i*2+1]<<8)); break;
    case 0x137: if(m.data_length_code<8)return; t.cellTemp[4]=(int16_t)(d[0]+(d[1]<<8)); t.eftTemp=(int16_t)(d[2]+(d[3]<<8)); t.eciTemp=(int16_t)(d[4]+(d[5]<<8)); t.senseTemp=(int16_t)(d[6]+(d[7]<<8)); break;
    case 0x139: if(m.data_length_code<6)return; t.deratedDsgI=d[0]+(d[1]<<8); t.deratedChgI=d[2]+(d[3]<<8); t.deratedRegenI=d[4]+(d[5]<<8); break;
    case 0x142: if(m.data_length_code<8)return; t.minV1Est=(int16_t)(d[0]+(d[1]<<8)); t.minV2Est=(int16_t)(d[2]+(d[3]<<8)); t.minSocEst=d[4]+(d[5]<<8); t.dsgLimTemp=d[6]+(d[7]<<8); break;
    case 0x143: if(m.data_length_code<8)return; for(int i=0;i<4;i++) t.cellSoc[i]=d[i*2]+(d[i*2+1]<<8); break;
    case 0x144: if(m.data_length_code<8)return; for(int i=0;i<4;i++) t.cellSoc[4+i]=d[i*2]+(d[i*2+1]<<8); break;
    case 0x145: if(m.data_length_code<8)return; for(int i=0;i<4;i++) t.cellSoc[8+i]=d[i*2]+(d[i*2+1]<<8); break;
    case 0x146: if(m.data_length_code<6)return; t.cellSoc[12]=d[0]+(d[1]<<8); t.cellSoc[13]=d[2]+(d[3]<<8); t.maxSoc=d[4]+(d[5]<<8); break;
    case 0x148: if(m.data_length_code<6)return; t.chgCellRule=d[0]+(d[1]<<8); t.chgCmdRateLtd=d[2]+(d[3]<<8); t.chgPostQuant=(int16_t)(d[4]+(d[5]<<8)); break;
    case 0x151: if(m.data_length_code<6)return; t.soe=d[4]+(d[5]<<8); break;
    case 0x212: if(m.data_length_code<4)return; t.odometer=d[0]|(d[1]<<8)|(d[2]<<16)|((uint32_t)d[3]<<24); break;
    case 0x162: if(m.data_length_code<7)return; t.bmsHwVer=d[1]; t.bmsFw[0]=d[4]; t.bmsFw[1]=d[5]; t.bmsFw[2]=d[6]; break;
    case 0x107: if(m.data_length_code<7)return; t.bodyFw[0]=d[4]; t.bodyFw[1]=d[5]; t.bodyFw[2]=d[6]; break;
    case 0x216: if(m.data_length_code<7)return; t.gtwFw[0]=d[4]; t.gtwFw[1]=d[5]; t.gtwFw[2]=d[6]; break;
    case 0x70B: if(m.data_length_code<4)return; t.motorFw[0]=d[1]; t.motorFw[1]=d[2]; t.motorFw[2]=d[3]; break;
    case 0x163: if(m.data_length_code<8)return; for(int i=0;i<6;i++) t.binId[i]=(char)d[2+i]; break;
    case 0x164: if(m.data_length_code<8)return; for(int i=0;i<8;i++) t.binId[6+i]=(char)d[i]; t.binId[14]=0; break;
    case 0x201:
      if(m.data_length_code<8)return;
      t.chargerOV=d[0]|(d[1]<<8)|(d[2]<<16)|((uint32_t)d[3]<<24);
      t.chargerOI=d[4]|(d[5]<<8)|(d[6]<<16)|((uint32_t)d[7]<<24);
      break;
    case 0x203:
      if(m.data_length_code<4)return;
      t.chargerIV=d[0]|(d[1]<<8)|(d[2]<<16)|((uint32_t)d[3]<<24);
      break;
    case 0x18c:
      if(m.data_length_code<6)return;
      t.motorI=((d[2]>>5)|((d[3]&31)<<3))+((((d[3]>>5)|((d[4]&31)<<3))&1)*256)-(((d[3]>>5)&1)*512);
      t.motorTemp=(((d[4]&63)<<2)|(d[3]>>6))-40;
      t.controllerTemp=(((d[5]&63)<<2)|(d[4]>>6))-40;
      break;
    case 0x38c:
      if(m.data_length_code<8)return;
      t.throttleOut=((d[3]>>2)|((d[4]&3)<<6))-(((d[4]>>1)&1)*256);
      t.throttle3=((d[5]>>4)|((d[6]&15)<<4))-(((d[6]>>3)&1)*256);
      t.throttle1=((d[6]>>4)|((d[7]&15)<<4))-(((d[7]>>3)&1)*256);
      break;
    case 0x140:
      if(m.data_length_code<4)return;
      t.humidity=d[0]+(d[1]<<8);
      { int32_t r=d[2]+(d[3]<<8); if(d[3]>>7) r-=65536; t.ambientTemp=(int16_t)r; }
      if(m.data_length_code>=6) t.socEkf=d[4]+(d[5]<<8);
      break;
    case 0x100:
      if(m.data_length_code<8)return;
      t.moduleUptime=(uint64_t)d[0]|((uint64_t)d[1]<<8)|((uint64_t)d[2]<<16)|((uint64_t)d[3]<<24)
                 |((uint64_t)d[4]<<32)|((uint64_t)d[5]<<40)|((uint64_t)d[6]<<48)|((uint64_t)d[7]<<56);
      break;
    case 0x112:
      if(m.data_length_code<6)return;
      t.imuRoll=(int16_t)(d[0]|(d[1]<<8));
      t.imuPitch=(int16_t)(d[2]|(d[3]<<8));
      t.imuYaw=(int16_t)(d[4]|(d[5]<<8));
      t.imuOrient=d[4];
      break;
    case 0x104:
      if(m.data_length_code<4)return;
      t.faultBits=(uint32_t)(d[0]&0x3F)
        |((uint32_t)(d[1]&0x3F)<<6)
        |((uint32_t)d[2]<<12)
        |((uint32_t)(d[3]&0x03)<<20);
      t.faultsSeen=true;
      break;
    case 0x07A:
      if(m.data_length_code<8)return;
      for(int i=0;i<8;i++) t.scooterId[i]=(char)d[i];
      t.scooterId[8]=0;
      break;
    case 0x091:
      if(m.data_length_code<8)return;
      for(int i=0;i<8;i++) t.vin[i]=(char)d[i];
      break;
    case 0x092:
      if(m.data_length_code<8)return;
      for(int i=0;i<8;i++) t.vin[8+i]=(char)d[i];
      break;
    case 0x093:
      if(m.data_length_code<1)return;
      t.vin[16]=(char)d[0]; t.vin[17]=0;
      break;
    case 0x110:
      if(m.data_length_code<6)return;
      t.imuAccX=(int16_t)(d[0]|(d[1]<<8));
      t.imuAccY=(int16_t)(d[2]|(d[3]<<8));
      t.imuAccZ=(int16_t)(d[4]|(d[5]<<8));
      t.accSeen=true;
      break;
    case 0x120:
      if(m.data_length_code<3)return;
      t.parkAssistA=d[2]; t.parkSeen=true;
      break;
    case 0x121:
      if(m.data_length_code<3)return;
      t.parkAssistB=d[2]; t.parkSeen=true;
      break;
    case 0x130:
      if(m.data_length_code<5)return;
      t.bmsUptime=(uint64_t)d[0]|((uint64_t)d[1]<<8)|((uint64_t)d[2]<<16)|((uint64_t)d[3]<<24)|((uint64_t)d[4]<<32);
      t.bmsUpSeen=true;
      break;
    case 0x154:
      if(m.data_length_code<8)return;
      t.boardTempRefV=d[0]+(d[1]<<8);
      t.vref2=d[2]+(d[3]<<8);
      t.vref3=d[4]+(d[5]<<8);
      t.mosfetPwrV=d[6]+(d[7]<<8);
      t.bdiagSeen=true;
      break;
    case 0x155:
      if(m.data_length_code<2)return;
      t.afeVreg=d[0]+(d[1]<<8);
      t.bdiagSeen=true;
      break;
    case 0x190:
      if(m.data_length_code<8)return;
      t.chaMode=d[0];
      t.chaUID=(uint32_t)d[5]|((uint32_t)d[6]<<8)|((uint32_t)d[7]<<16);
      t.chaSeen=true;
      break;
    case 0x206:
      if(m.data_length_code<8)return;
      { float f; memcpy(&f,&d[4],4); t.chgSocLimit=f; }
      t.chaSeen=true;
      break;
    case 0x209:
      if(m.data_length_code<3)return;
      t.motorMcuTemp=(int16_t)d[2];
      t.motorSeen=true;
      break;
    case 0x420:
      if(m.data_length_code<2)return;
      t.chaIref=(uint16_t)d[0]|((uint16_t)d[1]<<8);
      t.chaSeen=true;
      break;
    case 0x421:
      if(m.data_length_code<1)return;
      t.chaDoCV=1; t.chaSeen=true;
      break;
    case 0x422:
      if(m.data_length_code<1)return;
      t.chaStopCharging=d[0]; t.chaSeen=true;
      break;
    case 0x460:
      if(m.data_length_code<5)return;
      t.chaAckNack=d[2];
      t.chaNackReason=d[3];
      t.chaFWVer=d[4];
      t.chaSeen=true;
      break;
    case 0x601:
      if(m.data_length_code<4)return;
      t.mcRpm=(int32_t)((uint32_t)d[0]|((uint32_t)d[1]<<8)|((uint32_t)d[2]<<16)|((uint32_t)d[3]<<24));
      t.motorSeen=true;
      break;
    case 0x7B1:
    case 0x7B9:
      t.lastDiagMs=millis();
      break;
  }
}

void canTask(void *){
  Telemetry local;
  xSemaphoreTake(mtx, portMAX_DELAY);
  local = snap;
  xSemaphoreGive(mtx);
  uint32_t backlog = 0;
  unsigned long lastPublish = millis();
  for(;;){
    twai_message_t msg;
    bool got = (twai_receive(&msg,0)==ESP_OK);
    if(got){
      applyFrame(local, msg);
      backlog++;
    }
    // Publish on a time threshold too. Under sustained CAN traffic the RX
    // queue may never drain, which would otherwise leave snap stale.
    unsigned long now = millis();
    if(backlog && (now - lastPublish >= 20 || backlog >= 64)){
      xSemaphoreTake(mtx, portMAX_DELAY);
      snap = local;
      xSemaphoreGive(mtx);
      backlog = 0;
      lastPublish = now;
    }
    if(!got) vTaskDelay(pdMS_TO_TICKS(1));
  }
}

void setup(){
  mtx = xSemaphoreCreateMutex();          // created first so nothing can take a null handle
  logBootId = esp_random();
  WiFi.persistent(false); WiFi.disconnect(true,true); delay(200);
  WiFi.mode(WIFI_AP); delay(200);
  WiFi.softAP(AP_SSID,AP_PASS,6,0,4); WiFi.setTxPower(WIFI_POWER_8_5dBm);
  server.on("/",handleRoot); server.on("/data",handleData); server.on("/cells",handleCells); server.on("/charger",handleCharger); server.on("/extra",handleExtra); server.on("/all",handleAll); server.on("/chart",handleChart); server.on("/chartoff",handleChartOff); server.on("/log",handleLog); server.on("/ack",handleAck);
  server.on("/update", HTTP_POST, handleUpdateDone, handleUpdateUpload); server.begin();
  setupCAN();
  xTaskCreatePinnedToCore(canTask,"can",4096,NULL,2,NULL,0);
}

void loop(){
  server.handleClient();
  logSampleTick();
  vTaskDelay(pdMS_TO_TICKS(2));
}