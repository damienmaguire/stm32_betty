/*
 * stm32_betty — Gen 2 Prius Battery ECU on ZombieVerter VCU V1.3
 *
 * v17 / PHEV_Testing: EXTI7 CP duty + Type 2 State C
 * v18: PHEV charger work on main, plus 12 V uauxgain (default 223.4)
 */
#include "anain.h"
#include "bmw_crc.h"
#include "canhardware.h"
#include "digio.h"
#include "hwdefs.h"
#include "hwinit.h"
#include "param_save.h"
#include "params.h"
#include "stm32_can.h"
#include "stm32scheduler.h"
#include "terminal.h"
#include "terminalcommands.h"
#include <libopencm3/stm32/usart.h>
#include <math.h>
#include <string.h>
#include <libopencm3/stm32/can.h>
#include <libopencm3/stm32/usart.h>
#include <libopencm3/stm32/iwdg.h>
#include <libopencm3/stm32/gpio.h>
#include <libopencm3/stm32/timer.h>
#include <libopencm3/stm32/exti.h>
#include <libopencm3/cm3/nvic.h>
#include <math.h>
#include <string.h>
#include "canmap.h"

extern const TERM_CMD TermCmds[];

extern "C" void __cxa_pure_virtual()
{
    while (1);
}

#define CELLS_PER_MOD 16
#define NMOD 3
#define ADDR0 2
#define CELLS_PACK (CELLS_PER_MOD * NMOD)
#define PACKV_HOLD_FALLBACK 181.0f

enum DriveMode {
  MODE_HOLD = 0,
  MODE_CD = 1,
  MODE_EV = 2,
  MODE_RANGE = 3,
  MODE_CHARGE = 4
};

enum VehMode { VEH_HYBRID = 0, VEH_PHEV = 1 };
enum ObcStat { OBC_IDLE = 0, OBC_WAIT = 1, OBC_RUN = 2, OBC_STOP = 3, OBC_FAULT = 4 };

#define OBC_PWM_ARR 999

static uint8_t obcStat = OBC_IDLE;
static uint8_t obcChrq = 0, obcChpw = 0, obcIlmt = 0, obcChst = 0, obcCplt = 0;
static float obcUdc = 0, obcIdc = 0;
static uint8_t chstHigh = 0, chstN = 0, chstDuty = 0;
static uint8_t evCan = 0;
static uint8_t t15In = 0, hvReqIn = 0, chgRel = 0, wakeSrc = 0;
static bool sleepBlocked = false;
static bool cscPause = false;
static uint32_t quietSince = 0;
static bool chgHoldOff = false;

#define CP_DEMCR   (*(volatile uint32_t *)0xE000EDFC)
#define CP_DWTCTRL (*(volatile uint32_t *)0xE0001000)
#define CP_DWTCYC  (*(volatile uint32_t *)0xE0001004)
static volatile uint32_t cpRise = 0, cpHigh = 0, cpPer = 0, cpLastMs = 0;
static uint8_t cpDty = 0, evseA = 0;

static Stm32Scheduler *scheduler;
static CanHardware *priusCan;
static CanHardware *cscCan;

struct CellMod {
  bool exists;
  float cell[CELLS_PER_MOD];
  float temp[4];
  uint32_t lastMs;
};
static CellMod mods[NMOD];

static float packV = PACKV_HOLD_FALLBACK, lastGoodV = 0, packA = 0, minCell = 0, maxCell = 0;
static float tMin = 25, tMax = 25;
static uint8_t modulesSeen = 0;
static uint8_t cellsSeen = 0;
static uint16_t faultWord = 0;
static float socAh = 15.6f, socReal = 60, socOcv = 60;
static bool socSeeded = false;
static uint32_t tRest = 0, tBorn = 0, bootMs = 0, lastPriusRx = 0;
static uint8_t nextmes = 0, mescycle = 0;
static uint32_t uptimeSec = 0;

static volatile uint32_t millisCnt;
static uint32_t nowMs() { return millisCnt; }

static bool inBootGrace() {
  uint32_t g = (uint32_t)Param::GetInt(Param::bootgrace);
  return (nowMs() - bootMs) < g;
}

static uint8_t priusChecksum(uint16_t id, const uint8_t *data, uint8_t dlc) {
  uint16_t s = (id >> 8) + (id & 0xFF) + dlc;
  for (uint8_t i = 0; i < dlc - 1; i++)
    s += data[i];
  return (uint8_t)(s & 0xFF);
}

static void sendStd(CanHardware *bus, uint16_t id, const uint8_t *d, uint8_t len) {
  uint8_t buf[8] = {0};
  memcpy(buf, d, len);
  bus->Send(id, buf, len);
}

static int slotFromAddr(int addr) {
  if (addr < ADDR0 || addr > ADDR0 + NMOD - 1)
    return -1;
  return addr - ADDR0;
}

static float ocvSocFromCell(float v) {
  static const float vv[] = {3.20f, 3.40f, 3.50f, 3.55f, 3.62f, 3.70f,
                             3.78f, 3.85f, 3.92f, 4.00f, 4.10f};
  static const float ss[] = {0, 10, 20, 30, 40, 50, 60, 70, 80, 90, 100};
  const int n = 11;
  if (v <= vv[0])
    return ss[0];
  if (v >= vv[n - 1])
    return ss[n - 1];
  for (int i = 1; i < n; i++) {
    if (v <= vv[i]) {
      float f = (v - vv[i - 1]) / (vv[i] - vv[i - 1]);
      return ss[i - 1] + f * (ss[i] - ss[i - 1]);
    }
  }
  return 50;
}

static void applyOcv(float pct) {
  if (pct < 1)
    pct = 1;
  if (pct > 99)
    pct = 99;
  socOcv = pct;
  socReal = pct;
  socAh = Param::GetFloat(Param::packah) * (pct / 100.0f);
  socSeeded = true;
}

static float readCurrentA() {
  uint16_t raw = AnaIn::GP_analog1.Get();
  float vpin = raw * (3.3f / 4095.0f);
  Param::SetInt(Param::ibadc, raw);
  Param::SetFloat(Param::ibpin, vpin);
  float zero = Param::GetFloat(Param::ibzero);
  float div = Param::GetFloat(Param::ibdiv);
  float gain = Param::GetFloat(Param::ibgain);
  return ((vpin - zero) / div) * gain;
}

static void updatePackFromCsc() {
  float sumV = 0, cmin = 5, cmax = 0, tmn = 200, tmx = -100;
  uint8_t seen = 0;
  uint8_t cells = 0;
  uint32_t now = nowMs();
  for (int m = 0; m < NMOD; m++) {
    if (!mods[m].exists)
      continue;
    if (now - mods[m].lastMs > 5000) {
      mods[m].exists = false;
      continue;
    }
    seen++;
    for (int c = 0; c < CELLS_PER_MOD; c++) {
      float v = mods[m].cell[c];
      if (v < 0.5f || v > 5.0f)
        continue;
      cells++;
      sumV += v;
      if (v < cmin)
        cmin = v;
      if (v > cmax)
        cmax = v;
    }
    for (int t = 0; t < 4; t++) {
      float tp = mods[m].temp[t];
      if (tp <= -39)
        continue;
      if (tp >= 54.5f && tp <= 55.5f)
        continue;
      if (tp < tmn)
        tmn = tp;
      if (tp > tmx)
        tmx = tp;
    }
  }
  modulesSeen = seen;
  cellsSeen = cells;
  minCell = (cmin < 5) ? cmin : 0;
  maxCell = cmax;
  if (cells >= CELLS_PACK && sumV > 20.0f) {
    packV = sumV;
    lastGoodV = sumV;
    Param::SetFloat(Param::packvhold, sumV);
  } else if (lastGoodV > 20.0f) {
    packV = lastGoodV;
  } else {
    packV = Param::GetFloat(Param::packvhold);
  }
  if (tmn < 200)
    tMin = tmn;
  if (tmx > -100)
    tMax = tmx;
}

static void updateSoc(float dt) {
  if (dt <= 0 || dt > 1.0f)
    dt = 0.01f;
  socAh -= packA * dt / 3600.0f;
  float cap = Param::GetFloat(Param::packah);
  if (socAh < 0.1f)
    socAh = 0.1f;
  if (socAh > cap)
    socAh = cap;
  socReal = 100.0f * socAh / cap;
  if (minCell > 0.5f)
    socOcv = ocvSocFromCell(minCell);

  uint32_t now = nowMs();
  bool resting = (packA > -1.5f && packA < 1.5f && minCell > 0.5f);
  if (!resting)
    tRest = now;
  if (!socSeeded && minCell > 0.5f) {
    if ((resting && (now - tRest) >= 2000) || (now - tBorn) >= 5000)
      applyOcv(socOcv);
  } else if (socSeeded && resting && (now - tRest) >= 8000) {
    applyOcv(socOcv);
    tRest = now;
  }
}

static uint8_t holdSpoof() {
  float rmin = Param::GetFloat(Param::socrealmin);
  float rmax = Param::GetFloat(Param::socrealmax);
  float smin = Param::GetFloat(Param::spoofmin);
  float smax = Param::GetFloat(Param::spoofmax);
  float real = socReal;
  if (real < rmin)
    real = rmin;
  if (real > rmax)
    real = rmax;
  float spoof = smin + ((real - rmin) / (rmax - rmin)) * (smax - smin);
  if (spoof < smin)
    spoof = smin;
  if (spoof > smax)
    spoof = smax;
  return (uint8_t)(spoof + 0.5f);
}

static uint8_t socToReport() {
  int mode = Param::GetInt(Param::mode);
  if (mode == MODE_CD) {
    if (socReal > Param::GetFloat(Param::cdfloor))
      return (uint8_t)(Param::GetFloat(Param::cdspoof) + 0.5f);
    return holdSpoof();
  }
  if (mode == MODE_EV)
    return (uint8_t)(Param::GetFloat(Param::evspoof) + 0.5f);
  if (mode == MODE_CHARGE) {
    if (socReal >= Param::GetFloat(Param::chargeceil))
      return holdSpoof();
    return (uint8_t)(Param::GetFloat(Param::chargespoof) + 0.5f);
  }
  return holdSpoof();
}

static void limitsFromHealth(uint8_t &cdl, uint8_t &ccl) {
  cdl = (uint8_t)Param::GetInt(Param::cdl);
  ccl = (uint8_t)Param::GetInt(Param::ccl);
  faultWord = 0;

  bool grace = inBootGrace();
  if (modulesSeen < NMOD && !grace) {
    cdl = 20;
    ccl = 0;
    faultWord = 0x3030;
  }
  if (minCell > 0.5f && minCell < 3.30f)
    cdl = 20;
  if (maxCell > 4.00f)
    ccl = 10;
  if (minCell > 0.5f && minCell < 3.20f) {
    cdl = 0;
    faultWord = 0x0A7F;
  }
  if (maxCell > 4.05f) {
    ccl = 0;
    faultWord = 0x0A7F;
  }

  if (faultWord == 0) {
    int mode = Param::GetInt(Param::mode);
    if (mode == MODE_EV && ccl < 60)
      ccl = 60;
    if (mode == MODE_RANGE)
      cdl = 0;
    if (mode == MODE_CHARGE) {
      cdl = 0;
      if (socReal >= Param::GetFloat(Param::chargeceil))
        ccl = 0;
    }
  }
}

static void tx03B() {
  int32_t raw = (int32_t)(packA * 10.0f);
  if (raw > 2047)
    raw = 2047;
  if (raw < -2048)
    raw = -2048;
  uint16_t u = (uint16_t)(raw & 0x0FFF);
  uint16_t v = (uint16_t)packV;
  if (v > 510)
    v = 510;
  uint8_t d[5];
  d[0] = (u >> 8) & 0x0F;
  d[1] = u & 0xFF;
  d[2] = v >> 8;
  d[3] = v & 0xFF;
  d[4] = priusChecksum(0x03B, d, 5);
  sendStd(priusCan, 0x03B, d, 5);
}

static void tx3CB() {
  uint8_t cdl, ccl;
  limitsFromHealth(cdl, ccl);
  uint8_t soc = socToReport();
  uint8_t d[7];
  d[0] = cdl;
  d[1] = ccl;
  d[2] = 0;
  d[3] = (uint8_t)(soc * 2);
  d[4] = (uint8_t)((int)tMin & 0xFF);
  d[5] = (uint8_t)((int)tMax & 0xFF);
  d[6] = priusChecksum(0x3CB, d, 7);
  sendStd(priusCan, 0x3CB, d, 7);
}

static void tx3CD() {
  uint16_t v = (uint16_t)packV;
  if (v > 510)
    v = 510;
  uint8_t d[5];
  d[0] = faultWord >> 8;
  d[1] = faultWord & 0xFF;
  d[2] = v >> 8;
  d[3] = v & 0xFF;
  d[4] = priusChecksum(0x3CD, d, 5);
  sendStd(priusCan, 0x3CD, d, 5);
}

static void tx3C9() {
  uint16_t blockCv = (uint16_t)(packV / 14.0f * 100.0f + 0.5f);
  if (blockCv < 800)
    blockCv = 800;
  if (blockCv > 1800)
    blockCv = 1800;
  uint8_t d[8];
  d[0] = 0x03;
  d[1] = 0xFF;
  d[2] = 0x21;
  d[3] = (uint8_t)(blockCv >> 8);
  d[4] = (uint8_t)(blockCv & 0xFF);
  d[5] = d[3];
  d[6] = d[4];
  d[7] = priusChecksum(0x3C9, d, 8);
  sendStd(priusCan, 0x3C9, d, 8);
}

static void tx4D1() {
  uint8_t d[8] = {0x11, 0x00, 0x01, 0x02, 0x00, 0x00, 0x00, 0x00};
  sendStd(priusCan, 0x4D1, d, 8);
}

static void pollBmw() {
  if (!cscCan || cscPause)
    return;
  if (nextmes >= 6) {
    nextmes = 0;
    mescycle++;
    if (mescycle > 0x0F)
      mescycle = 0;
  }
  uint16_t id = 0x080 + nextmes;
  uint8_t d[8] = {0xC7, 0x10, 0x00, 0x00, 0x40, 0x01, 0x00, 0x00};
  d[6] = (uint8_t)(mescycle << 4);
  d[7] = BmwCrc::calc(id, d, 8, nextmes);
  sendStd(cscCan, id, d, 8);
  nextmes++;
}

static void handleBmw(uint32_t canId, uint32_t data[2], uint8_t /*dlc*/) {
  uint8_t b[8];
  memcpy(b, data, 8);
  int addr = (int)(canId & 0xF);
  int slot = slotFromAddr(addr);
  if (slot < 0)
    return;
  mods[slot].exists = true;
  mods[slot].lastMs = nowMs();
  int mid = (int)((canId >> 4) & 0xF);
  if (mid >= 2 && mid <= 7) {
    int base = (mid - 2) * 3;
    for (int i = 0; i < 3; i++) {
      int idx = base + i;
      if (idx >= CELLS_PER_MOD)
        break;
      uint16_t mv = (uint16_t)b[i * 2] | ((uint16_t)b[i * 2 + 1] << 8);
      if (mv > 500 && mv < 5000)
        mods[slot].cell[idx] = mv * 0.001f;
    }
  }
  if (canId >= 0x182 && canId <= 0x184) {
    for (int i = 0; i < 4; i++)
      mods[slot].temp[i] = (float)b[i] - 40.0f;
  }
}

static bool CscRx(uint32_t canId, uint32_t *data, uint8_t dlc) {
  handleBmw(canId, data, dlc);
  return false;
}
static void CscClear() {}

static bool PriusRx(uint32_t canId, uint32_t *data, uint8_t dlc) {
  lastPriusRx = nowMs();
  if (canId == 0x529 && dlc >= 5) {
    uint8_t b[8];
    memcpy(b, data, 8);
    evCan = (b[4] & 0x40) ? 1 : 0;
    if (evCan && Param::GetInt(Param::evfollow) &&
        Param::GetInt(Param::mode) != MODE_CHARGE &&
        Param::GetInt(Param::mode) != MODE_EV)
      Param::SetInt(Param::mode, MODE_EV);
  }
  return false;
}
static void PriusClear() {}

static bool carAwake() {
  if (lastPriusRx == 0)
    return false;
  return (nowMs() - lastPriusRx) < 1000;
}

static void obcPwm(uint8_t chrqOn, uint8_t chpwPct, uint8_t ilmtPct);
static bool packAllowsCharge();

static void updateCpDuty() {
  if (cpLastMs == 0 || (nowMs() - cpLastMs) > 200) {
    cpDty = 0;
    evseA = 0;
    return;
  }
  uint32_t per = cpPer;
  uint32_t hi = cpHigh;
  if (per < 36000 || per > 144000)
    return;
  uint32_t d = hi * 100 / per;
  if (d > 100)
    d = 100;
  cpDty = (uint8_t)d;
  if (d >= 10 && d <= 85)
    evseA = (uint8_t)((d * 6 + 5) / 10);
  else
    evseA = 0;
}

static void cpDutyInit() {
  CP_DEMCR |= (1u << 24);
  CP_DWTCTRL |= 1u;
  exti_select_source(EXTI7, GPIOD);
  exti_set_trigger(EXTI7, EXTI_TRIGGER_BOTH);
  exti_enable_request(EXTI7);
  nvic_enable_irq(NVIC_EXTI9_5_IRQ);
}

extern "C" void exti9_5_isr(void) {
  if (!exti_get_flag_status(EXTI7))
    return;
  exti_reset_request(EXTI7);
  uint32_t t = CP_DWTCYC;
  bool pin = gpio_get(GPIOD, GPIO7) != 0;
  if (pin) {
    uint32_t per = t - cpRise;
    cpRise = t;
    if (per > 36000 && per < 144000)
      cpPer = per;
  } else {
    cpHigh = t - cpRise;
  }
  cpLastMs = millisCnt;
}


static void spinMs(uint16_t ms) {
  while (ms--) {
    iwdg_reset();
    for (volatile uint32_t d = 0; d < 9000; d++)
      ;
  }
}

/* EN=1 STB_N=0 = Go-to-Sleep so INH floats, then drop PSU_EN.
 * If the sleep-override jumper is still fitted we come back and restore. */
static void goSleep() {
  obcPwm(0, 0, 0);
  DigIo::oil_pwm.Clear();
  DigIo::gp_out1.Clear();
  chgRel = 0;
  cscPause = true;
  spinMs(100);
  DigIo::CANEN.Set();
  DigIo::CANSBY.Clear();
  spinMs(5);
  DigIo::PSU_EN.Clear();
  spinMs(300);
  DigIo::CANSBY.Set();
  DigIo::PSU_EN.Set();
  cscPause = false;
  sleepBlocked = true;
}

static void servicePower() {
  t15In = DigIo::t15_digi.Get() ? 1 : 0;
  hvReqIn = DigIo::HV_req.Get() ? 1 : 0;
  wakeSrc = (uint8_t)((t15In ? 1 : 0) | (hvReqIn ? 2 : 0));

  uint8_t wantRel = (hvReqIn && !t15In &&
                     Param::GetInt(Param::chg) &&
                     packAllowsCharge()) ? 1 : 0;
  if (wantRel)
    DigIo::gp_out1.Set();
  else
    DigIo::gp_out1.Clear();
  chgRel = wantRel;

  bool keep = t15In || hvReqIn;
  if (keep) {
    quietSince = nowMs();
    sleepBlocked = false;
    return;
  }
  if (!Param::GetInt(Param::sleepen) || sleepBlocked || inBootGrace())
    return;
  uint32_t need = (uint32_t)Param::GetInt(Param::sleeptime);
  if ((nowMs() - quietSince) >= need)
    goSleep();
}

static void obcPwm(uint8_t chrqOn, uint8_t chpwPct, uint8_t ilmtPct) {
  if (chpwPct > 100)
    chpwPct = 100;
  if (ilmtPct > 100)
    ilmtPct = 100;
  timer_set_oc_value(TIM3, TIM_OC1, (uint32_t)ilmtPct * (OBC_PWM_ARR + 1) / 100);
  timer_set_oc_value(TIM3, TIM_OC2, (uint32_t)chpwPct * (OBC_PWM_ARR + 1) / 100);
  if (chrqOn)
    DigIo::PWM3.Set();
  else
    DigIo::PWM3.Clear();
  obcChrq = chrqOn;
  obcChpw = chpwPct;
  obcIlmt = ilmtPct;
}

static bool packAllowsCharge() {
  if (cellsSeen < CELLS_PACK)
    return false;
  if (faultWord != 0)
    return false;

  if (maxCell >= 4.00f ||
      packV >= Param::GetFloat(Param::Voltspnt) ||
      socReal >= Param::GetFloat(Param::chargeceil))
    chgHoldOff = true;

  if (!hvReqIn)
    chgHoldOff = false;
  else if (maxCell > 0.5f && maxCell <= 3.92f &&
           packV < (Param::GetFloat(Param::Voltspnt) - 2.0f) &&
           socReal < (Param::GetFloat(Param::chargeceil) - 2.0f))
    chgHoldOff = false;

  if (chgHoldOff)
    return false;
  return true;
}

static void sampleChst() {
  if (DigIo::brake_in.Get())
    chstHigh++;
  if (++chstN >= 100) {
    chstDuty = chstHigh;
    chstHigh = 0;
    chstN = 0;
    if (chstDuty < 10)
      obcChst = 0;
    else if (chstDuty < 38)
      obcChst = 1;
    else if (chstDuty < 68)
      obcChst = 2;
    else
      obcChst = 3;
  }
}

static void readObcSense() {
  float p1 = AnaIn::throttle1.Get() * (3.3f / 4095.0f);
  float p2 = AnaIn::throttle2.Get() * (3.3f / 4095.0f);
  Param::SetFloat(Param::vchgpin, p1);
  Param::SetFloat(Param::ichgpin, p2);
  float vchg = p1 * 2.0f;
  float ichg = p2 * 2.0f;
  obcUdc = (vchg - Param::GetFloat(Param::vchgzero)) * Param::GetFloat(Param::vchgscale);
  if (obcUdc < 0)
    obcUdc = 0;
  obcIdc = (ichg - Param::GetFloat(Param::ichgzero)) * Param::GetFloat(Param::ichgscale);
}

static void setPilotC(uint8_t on) {
  if (on)
    DigIo::oil_pwm.Set();
  else
    DigIo::oil_pwm.Clear();
  Param::SetInt(Param::cpc, on ? 1 : 0);
}

static void serviceObc() {
  readObcSense();

  uint8_t rawCplt = DigIo::start_in.Get() ? 1 : 0;
  if (Param::GetInt(Param::cpltpol) == 0)
    rawCplt = rawCplt ? 0 : 1;
  obcCplt = hvReqIn || rawCplt;

  if (t15In || !chgRel) {
    setPilotC(0);
    obcPwm(0, 0, 0);
    if (Param::GetInt(Param::vehmode) != VEH_PHEV)
      obcStat = OBC_IDLE;
    else if (t15In)
      obcStat = OBC_IDLE;
    return;
  }

  if (Param::GetInt(Param::vehmode) != VEH_PHEV) {
    setPilotC(0);
    obcPwm(0, 0, 0);
    obcStat = OBC_IDLE;
    return;
  }

  if (obcChst == 3) {
    setPilotC(0);
    obcPwm(0, 0, 0);
    obcStat = OBC_FAULT;
    return;
  }

  if (!Param::GetInt(Param::chg) || !packAllowsCharge()) {
    setPilotC(0);
    obcPwm(0, 0, 0);
    obcStat = packAllowsCharge() ? OBC_STOP : OBC_FAULT;
    if (!Param::GetInt(Param::chg))
      obcStat = OBC_IDLE;
    return;
  }

  if (!hvReqIn) {
    setPilotC(0);
    obcPwm(0, 0, 0);
    obcStat = OBC_WAIT;
    return;
  }

  setPilotC(1);
  uint8_t duty = (uint8_t)Param::GetInt(Param::chpwdty);
  uint8_t lim = (uint8_t)Param::GetInt(Param::ilmtdty);
  if (evseA > 0 && evseA < 16) {
    uint8_t cap = (uint8_t)(evseA * 100 / 16);
    if (lim > cap)
      lim = cap;
  }
  obcPwm(1, duty, lim);
  obcStat = OBC_RUN;
}

static void publish() {
  Param::SetFloat(Param::udc, packV);
  Param::SetFloat(Param::idc, packA);
  Param::SetInt(Param::soc, socToReport());
  Param::SetFloat(Param::socreal, socReal);
  Param::SetFloat(Param::sococv, socOcv);
  Param::SetFloat(Param::socah, socAh);
  Param::SetFloat(Param::umin, minCell);
  Param::SetFloat(Param::umax, maxCell);
  float dv = 0;
  if (minCell > 0.5f && maxCell > minCell)
    dv = maxCell - minCell;
  Param::SetFloat(Param::deltav, dv);
  Param::SetFloat(Param::tmpmin, tMin);
  Param::SetFloat(Param::tmpmax, tMax);
  Param::SetInt(Param::mods, modulesSeen);
  Param::SetInt(Param::fault, faultWord);
  Param::SetInt(Param::cells, cellsSeen);
  Param::SetInt(Param::version, VER);
  Param::SetFloat(Param::power, packV * packA / 1000.0f);
  Param::SetInt(Param::obcstat, obcStat);
  Param::SetFloat(Param::obc_udc, obcUdc);
  Param::SetFloat(Param::obc_idc, obcIdc);
  Param::SetInt(Param::chst, obcChst);
  Param::SetInt(Param::chstdty, chstDuty);
  Param::SetInt(Param::cplt, obcCplt);
  Param::SetInt(Param::chrq, obcChrq);
  Param::SetInt(Param::chpw, obcChpw);
  Param::SetInt(Param::ilmt, obcIlmt);
  Param::SetInt(Param::evcan, evCan);
  Param::SetInt(Param::t15, t15In);
  Param::SetInt(Param::hvreq, hvReqIn);
  Param::SetInt(Param::chgrel, chgRel);
  Param::SetInt(Param::wakesrc, wakeSrc);
  Param::SetInt(Param::cpdty, cpDty);
  Param::SetInt(Param::evsea, evseA);
  Param::SetInt(Param::uptime, (int)uptimeSec);
  if (hvReqIn && !t15In && (obcStat == OBC_RUN || chgRel))
    Param::SetInt(Param::opmode, 6);
  else if (carAwake() || t15In)
    Param::SetInt(Param::opmode, Param::GetInt(Param::mode) + 1);
  else
    Param::SetInt(Param::opmode, 0);
  /* 12 V input is on PB1. V1.3 divides it with 8.2 kOhm over 1.8 kOhm.
   * With a 3.3 V, 12-bit ADC that is about 223.4 counts per volt:
   *   1.8 / (8.2 + 1.8) * 4095 / 3.3 = 223.4
   * The divider is fed from the 12 V connector pin, before the reverse
   * diode, so this reading is the incoming 12 V bus. Divide the raw ADC
   * value by uauxgain. If a meter on that pin disagrees, trim uauxgain. */
  float gain = Param::GetFloat(Param::uauxgain);
  float uaux = 0;
  if (gain > 1.0f)
    uaux = (float)AnaIn::uaux.Get() / gain;
  Param::SetFloat(Param::uaux, uaux);
}

static void Ms1Task() {
  millisCnt++;
  sampleChst();
  static uint8_t div = 0;
  if (++div < 8)
    return;
  div = 0;
  tx03B();
}

static void Ms10Task() {
  packA = readCurrentA();
  updatePackFromCsc();
  updateSoc(0.010f);
  pollBmw();
}

static void Ms100Task() {
  iwdg_reset();
  tx3CB();
  tx3CD();
  tx3C9();
  servicePower();
  updateCpDuty();
  serviceObc();
  publish();
  if (scheduler)
    Param::SetFloat(Param::cpuload, scheduler->GetCpuLoad() / 10.0f);
  DigIo::led_out.Toggle();
}

static void Ms1000Task() {
  tx4D1();
  uptimeSec++;
}

extern "C" void tim4_isr(void) { scheduler->Run(); }

void Param::Change(Param::PARAM_NUM /*paramNum*/) {}

static void SetCanFilters() {
  priusCan->RegisterUserMessage(0x038);
  priusCan->RegisterUserMessage(0x348);
  priusCan->RegisterUserMessage(0x529);

  cscCan->RegisterUserMessage(0x122);
  cscCan->RegisterUserMessage(0x132);
  cscCan->RegisterUserMessage(0x142);
  cscCan->RegisterUserMessage(0x152);
  cscCan->RegisterUserMessage(0x162);
  cscCan->RegisterUserMessage(0x172);
  cscCan->RegisterUserMessage(0x123);
  cscCan->RegisterUserMessage(0x133);
  cscCan->RegisterUserMessage(0x143);
  cscCan->RegisterUserMessage(0x153);
  cscCan->RegisterUserMessage(0x163);
  cscCan->RegisterUserMessage(0x173);
  cscCan->RegisterUserMessage(0x124);
  cscCan->RegisterUserMessage(0x134);
  cscCan->RegisterUserMessage(0x144);
  cscCan->RegisterUserMessage(0x154);
  cscCan->RegisterUserMessage(0x164);
  cscCan->RegisterUserMessage(0x174);
  cscCan->RegisterUserMessage(0x182);
  cscCan->RegisterUserMessage(0x183);
  cscCan->RegisterUserMessage(0x184);
  cscCan->RegisterUserMessage(0x202);
  cscCan->RegisterUserMessage(0x203);
  cscCan->RegisterUserMessage(0x204);
}

int main(void) {
  iwdg_reset();
  clock_setup();
  gpio_primary_remap(AFIO_MAPR_SWJ_CFG_JTAG_OFF_SW_ON,
                   AFIO_MAPR_CAN2_REMAP);
  rtc_setup();
  nvic_setup();
  DIG_IO_CONFIGURE(DIG_IO_LIST);
  ANA_IN_CONFIGURE(ANA_IN_LIST);
  tim3_setup();

  Stm32Scheduler s(TIM4);
  scheduler = &s;

  parm_load();
  iwdg_reset();
  AnaIn::Start();

  DigIo::CANEN.Set();
  DigIo::CANSBY.Set();
  DigIo::PSU_EN.Set();
  DigIo::gp_out1.Clear();
  DigIo::oil_pwm.Clear();
  cpDutyInit();
  DigIo::inv_out.Clear();

  Terminal t(USART3, TermCmds, false, true, !Param::GetBool(Param::UseRS232));

  Stm32Can can0(CAN1, CanHardware::Baud500);
  Stm32Can can1(CAN2, CanHardware::Baud500, true);
  priusCan = &can1;
  cscCan = &can0;

  CanMap cm(&can0);
  TerminalCommands::SetCanMap(&cm);

  FunctionPointerCallback cbCsc(CscRx, CscClear);
  can0.AddCallback(&cbCsc);
  FunctionPointerCallback cbPrius(PriusRx, PriusClear);
  can1.AddCallback(&cbPrius);
  SetCanFilters();

  obcPwm(0, 0, 0);
  packV = Param::GetFloat(Param::packvhold);
  packA = 0;
  faultWord = 0;
  bootMs = nowMs();
  tBorn = nowMs();
  quietSince = nowMs();

  s.AddTask(Ms1Task, 1);
  s.AddTask(Ms10Task, 10);
  s.AddTask(Ms100Task, 100);
  s.AddTask(Ms1000Task, 1000);

  while (1) {
    t.Run();
  }
}
