// MIFARE Classic 读写引擎（实现）
//
// 一次完整流程：
//   probe()      选卡 → 确认是 Classic → 记下类型/扇区数
//   crackAll()   字典扫密钥（先 sector 0 快扫，命中后刷全卡，剩下逐个扇区补）
//   readAll()    用已知 key 读全卡块 + trailer，顺带从 trailer 提取 Key B
//   save()       写 SD：<name>.mfc（元数据+密钥位图）/ <name>.mfd（原始数据）
//
// 为什么不在这里做 nested/darkside：那两个攻击都要求设备「扮演一张 Classic 卡」
// 去骗取读卡器的 nonce，而当前模拟层只接受 NTAG/Ultralight。先把读侧做扎实。
#include "mfc.h"
#include "mfc_keys.h"
#include "nfc_reader.h"
#include "capture.h"

#include <SD.h>
#include <SPI.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace mfc {

static Card s_card;
static char s_err[40] = "";

static const char* kDir = "/caplab/mfc";
static const char* kSdDict = "/caplab/mfkeys.txt";

// SD 上追加的字典（内置 2511 条之外的）
static uint8_t (*s_sdKeys)[6] = nullptr;
static uint16_t s_sdCount = 0;
static constexpr uint16_t kSdMax = 512;

static void setErr(const char* s) { snprintf(s_err, sizeof(s_err), "%s", s); }
const char* lastError() { return s_err; }
const Card& card() { return s_card; }
bool ready() { return s_card.present; }

void reset() {
    s_card = Card{};
    s_err[0] = 0;
}

// ── 字典 ─────────────────────────────────────────────────
int dictCount() { return (int)kMfcDictCount + (int)s_sdCount; }

static const uint8_t* dictAt(int i) {
    if (i < 0) return nullptr;
    if (i < (int)kMfcDictCount) return kMfcDictKeys[i];
    i -= (int)kMfcDictCount;
    return (i < (int)s_sdCount) ? s_sdKeys[i] : nullptr;
}

// 每行 12 个十六进制字符，'#' 开头或空行忽略；行尾允许注释
int dictLoadSd() {
    if (!capture::cardReady()) return 0;
    File f = SD.open(kSdDict);
    if (!f) return 0;
    if (!s_sdKeys) {
        s_sdKeys = (uint8_t(*)[6])malloc((size_t)kSdMax * 6);
        if (!s_sdKeys) { f.close(); return 0; }
    }
    int added = 0;
    while (f.available() && s_sdCount < kSdMax) {
        String ln = f.readStringUntil('\n');
        ln.trim();
        if (ln.isEmpty() || ln[0] == '#') continue;
        if (ln.length() < 12) continue;
        uint8_t k[6];
        bool ok = true;
        for (int i = 0; i < 6; i++) {
            char h[3] = {ln[i * 2], ln[i * 2 + 1], 0};
            char* end = nullptr;
            long v = strtol(h, &end, 16);
            if (!end || *end) { ok = false; break; }
            k[i] = (uint8_t)v;
        }
        if (!ok) continue;
        memcpy(s_sdKeys[s_sdCount], k, 6);
        s_sdCount++;
        added++;
    }
    f.close();
    Serial.printf("[mfc] sd dict +%d (total %d)\n", added, dictCount());
    return added;
}

// 追加一把到内存字典（SD 字典之后）。已存在（内置或 SD）则不重复。
int dictAdd(const uint8_t key[6]) {
    for (int i = 0; i < dictCount(); i++) {
        const uint8_t* k = dictAt(i);
        if (k && !memcmp(k, key, 6)) return 0;
    }
    if (!s_sdKeys) {
        s_sdKeys = (uint8_t(*)[6])malloc((size_t)kSdMax * 6);
        if (!s_sdKeys) return 0;
    }
    if (s_sdCount >= kSdMax) return 0;
    memcpy(s_sdKeys[s_sdCount], key, 6);
    s_sdCount++;
    return 1;
}

bool injectKey(uint8_t sector, bool useB, const uint8_t key[6]) {
    if (sector >= kMaxSectors) return false;
    if (useB) {
        memcpy(s_card.keyB[sector], key, 6);
        s_card.haveB |= (1ULL << sector);
    } else {
        memcpy(s_card.keyA[sector], key, 6);
        s_card.haveA |= (1ULL << sector);
    }
    return true;
}

// ── 探测 ─────────────────────────────────────────────────
// 无参版本：直接探测到 s_card，避免调用方在栈上放 4.9KB 的 Card 拷贝。
bool probe() { return probe(s_card); }

bool probe(Card& c) {
    // 先探到临时区，成功才覆盖 s_card：读卡失败时不能把已经 load 进来的
    // 存档数据抹掉，否则「从存档看信息」这个用法就不成立了。
    static Card tmp;          // .bss，4.9KB，不占任务栈
    tmp = Card{};
    s_err[0] = 0;

    if (!nfc::mfcSelect()) {
        setErr(nfc::lastError());
        return false;
    }

    uint8_t ty = 0, sec = 0, blk = 0;
    uint16_t atqa = 0;
    uint8_t sak = 0;
    char uid[20] = {0}, tp[26] = {0};
    if (!nfc::mfcInfo(ty, atqa, sak, sec, blk, uid, sizeof(uid), tp, sizeof(tp))) {
        setErr("info failed");
        return false;
    }

    tmp.present = true;
    tmp.typeCode = ty;
    tmp.atqa = atqa;
    tmp.sak = sak;
    snprintf(tmp.uid, sizeof(tmp.uid), "%s", uid);
    snprintf(tmp.type, sizeof(tmp.type), "%s", tp);
    tmp.sectors = sec;
    tmp.blocks = blk;
    tmp.bytes = (uint16_t)blk * 16;

    s_card = tmp;
    if (&c != &s_card) c = s_card;
    Serial.printf("[mfc] %s uid=%s atqa=%04X sak=%02X sectors=%u blocks=%u\n", s_card.type, s_card.uid,
                  s_card.atqa, s_card.sak, s_card.sectors, s_card.blocks);
    return true;
}

// ── 块映射 ───────────────────────────────────────────────
static uint8_t trailerBlock(uint8_t sector) {
    return (sector < 32) ? (uint8_t)(sector * 4 + 3) : (uint8_t)(128 + (sector - 32) * 16 + 15);
}
static uint8_t firstBlockOf(uint8_t sector) {
    return (sector < 32) ? (uint8_t)(sector * 4) : (uint8_t)(128 + (sector - 32) * 16);
}

// ── 认证 / 读写 ───────────────────────────────────────────
bool auth(uint8_t block, const uint8_t key[6], bool useB) {
    return useB ? nfc::mfcAuthB(block, key) : nfc::mfcAuthA(block, key);
}

bool readBlock(uint8_t block, uint8_t out[16], const uint8_t key[6], bool useB) {
    if (!auth(block, key, useB)) return false;
    return nfc::mfcRead(block, out);
}

bool writeBlock(uint8_t block, const uint8_t in[16], const uint8_t key[6], bool useB) {
    if (!auth(block, key, useB)) return false;
    const bool ok = nfc::mfcWrite(block, in);
    // 写完（尤其 trailer）加密会话就废了，必须重新选卡才能继续
    nfc::mfcReseat();
    return ok;
}

// ── 字典扫描 ─────────────────────────────────────────────
// limit<=0 表示扫到末尾；from 用于"快扫过的部分不重复"
static Progress s_prog;

const Progress& progress() { return s_prog; }

static int scanDict(uint8_t block, bool useB, int from, uint8_t out[6], int limit,
                    void (*tick)(void*), void* ctx) {
    const int n = dictCount();
    const int end = (limit > 0 && limit < n) ? limit : n;
    s_prog.keyIdx = (from < 0 ? 0 : from);
    s_prog.keys = end;
    s_prog.sectors = s_card.sectors;
    for (int i = (from < 0 ? 0 : from); i < end; i++) {
        const uint8_t* k = dictAt(i);
        if (!k) break;
        s_prog.keyIdx = i;
        if (auth(block, k, useB)) {
            memcpy(out, k, 6);
            return i;
        }
        if (tick && (i & 15) == 0) tick(ctx);
        if (!nfc::mfcReseat()) {
            setErr("card lost");
            s_card.present = false;
            return -1;
        }
    }
    return -1;
}

int dictFind(uint8_t block, bool useB, uint8_t out[6], int from) {
    return scanDict(block, useB, from, out, 0, nullptr, nullptr);
}

// 用已经拿到的 key 去试还没开的扇区（同一张卡全卡同 key 是最常见的情况）
static int syncKeys(void (*tick)(void*), void* ctx) {
    int added = 0;
    for (uint8_t s = 0; s < s_card.sectors; s++) {
        const uint64_t m = 1ULL << s;
        if ((s_card.haveA | s_card.haveB) & m) continue;

        const uint8_t tb = trailerBlock(s);
        s_prog.sector = s;
        s_prog.found = (uint8_t)__builtin_popcountll(s_card.haveA | s_card.haveB);
        bool done = false;
        for (uint8_t j = 0; j < s_card.sectors && !done; j++) {
            if (!(s_card.haveA & (1ULL << j))) continue;
            if (auth(tb, s_card.keyA[j], false)) {
                memcpy(s_card.keyA[s], s_card.keyA[j], 6);
                s_card.haveA |= m;
                done = true;
            } else if (!nfc::mfcReseat()) {
                setErr("card lost");
                s_card.present = false;
                return added;
            }
        }
        for (uint8_t j = 0; j < s_card.sectors && !done; j++) {
            if (!(s_card.haveB & (1ULL << j))) continue;
            if (auth(tb, s_card.keyB[j], true)) {
                memcpy(s_card.keyB[s], s_card.keyB[j], 6);
                s_card.haveB |= m;
                done = true;
            } else if (!nfc::mfcReseat()) {
                setErr("card lost");
                s_card.present = false;
                return added;
            }
        }
        if (done) added++;
        if (tick) tick(ctx);
    }
    return added;
}

int crackAll(void (*tick)(void*), void* ctx) {
    if (!s_card.present) {
        setErr("no card");
        return 0;
    }
    int added = 0;
    uint8_t key[6];

    // 1) 先想办法打开 sector 0 —— 现实中绝大多数卡全卡同一把钥匙
    if (!(s_card.haveA & 1ULL)) {
        int i = scanDict(0, false, 0, key, kMfcDictFast, tick, ctx);
        if (i < 0) i = scanDict(0, false, kMfcDictFast, key, 0, tick, ctx);
        if (i >= 0) {
            memcpy(s_card.keyA[0], key, 6);
            s_card.haveA |= 1ULL;
            added++;
        }
    }
    if (!s_card.present) return added;

    if (!(s_card.haveA & 1ULL) && !(s_card.haveB & 1ULL)) {
        int i = scanDict(0, true, 0, key, kMfcDictFast, tick, ctx);
        if (i < 0) i = scanDict(0, true, kMfcDictFast, key, 0, tick, ctx);
        if (i >= 0) {
            memcpy(s_card.keyB[0], key, 6);
            s_card.haveB |= 1ULL;
            added++;
        }
    }
    if (!s_card.present) return added;

    // 2) 用已知 key 刷全卡
    added += syncKeys(tick, ctx);
    if (!s_card.present) return added;

    // 3) 还没开的扇区：各自扫前 600 条。
    //    完整 2511 条 × 40 扇区太慢（4K 卡最坏要几分钟），而字典是按命中率排序的，
    //    前 600 条已经覆盖绝大多数厂商/系统商密钥。真想全扫可以串口逐块 dict。
    const int perSector = 600;
    for (uint8_t s = 0; s < s_card.sectors; s++) {
        const uint64_t m = 1ULL << s;
        if ((s_card.haveA | s_card.haveB) & m) continue;

        const uint8_t tb = trailerBlock(s);
        s_prog.sector = s;
        s_prog.found = (uint8_t)__builtin_popcountll(s_card.haveA | s_card.haveB);
        int i = scanDict(tb, false, 0, key, perSector, tick, ctx);
        if (i >= 0) {
            memcpy(s_card.keyA[s], key, 6);
            s_card.haveA |= m;
            added++;
            continue;
        }
        if (!s_card.present) break;

        i = scanDict(tb, true, 0, key, perSector, tick, ctx);
        if (i >= 0) {
            memcpy(s_card.keyB[s], key, 6);
            s_card.haveB |= m;
            added++;
        }
        if (!s_card.present) break;
    }

    Serial.printf("[mfc] crack done: %u/%u sectors, err=%s\n", (unsigned)__builtin_popcountll(s_card.haveA | s_card.haveB),
                  (unsigned)s_card.sectors, s_err[0] ? s_err : "-");
    return added;
}

// ── 读全卡 ───────────────────────────────────────────────
bool readAll() {
    if (!s_card.present) return false;
    int okBlocks = 0;

    for (uint8_t s = 0; s < s_card.sectors; s++) {
        const uint64_t m = 1ULL << s;
        const bool hasA = (s_card.haveA & m) != 0;
        const bool hasB = (s_card.haveB & m) != 0;
        if (!hasA && !hasB) continue;

        const uint8_t tb = trailerBlock(s);
        bool authed = hasA && auth(tb, s_card.keyA[s], false);
        if (!authed && hasB) authed = auth(tb, s_card.keyB[s], true);
        if (!authed) {
            if (!nfc::mfcReseat()) {
                setErr("card lost");
                s_card.present = false;
                return false;
            }
            continue;
        }

        for (uint8_t b = firstBlockOf(s); b <= tb; b++) {
            uint8_t buf[16];
            if (nfc::mfcRead(b, buf)) {
                memcpy(s_card.data + (size_t)b * 16, buf, 16);
                s_card.blkOk[b] = 1;
                okBlocks++;
            } else {
                // 单块失败多半是同一扇区掉会话，补一次 select 再继续
                nfc::mfcReseat();
                auth(tb, hasA ? s_card.keyA[s] : s_card.keyB[s], !hasA);
            }
        }

        // trailer 里带着 Key B（当访问位允许读时）。全 0 / 全 F 视为不可读。
        if (s_card.blkOk[tb]) {
            const uint8_t* t = s_card.data + (size_t)tb * 16;
            bool zero = true, ff = true;
            for (int i = 10; i < 16; i++) {
                if (t[i]) zero = false;
                if (t[i] != 0xFF) ff = false;
            }
            if (!zero && !ff) {
                memcpy(s_card.keyB[s], t + 10, 6);
                s_card.haveB |= m;
            }
        }
    }

    Serial.printf("[mfc] read %d blocks\n", okBlocks);
    return okBlocks > 0;
}

// ── 写回实体卡（克隆）────────────────────────────────────
// 把内存里的卡数据写到实体卡。安全规则：
//   1. 块 0 永远不写（UID 块，写错直接废卡；UID 可改卡改 UID 是另一套流程）
//   2. trailer（访问位/密钥块）只在 withTrailers=true 时写 —— 把存档的
//      访问位写进别的卡有锁死风险，默认跳过
//   3. 只写 blkOk 的块（存档里没读到的块不碰）
// 返回成功写入的块数；卡不在/认证全败返回 -1。
int writeAll(bool withTrailers, void (*tick)(void*), void* ctx) {
    if (!s_card.present || s_card.sectors == 0) {
        setErr("empty (先 load 存档)");
        return -1;
    }

    // 选实体卡并比对 UID：防止把 A 卡的数据写到 B 卡上（块 0 不写时
    // UID 本来就不一致，所以这里只警告不中断；一致才说明是"回写原卡"）。
    char uid[20] = {0};
    uint16_t atqa = 0;
    uint8_t sak = 0, sec = 0, blk = 0;
    char tp[26] = {0};
    uint8_t tyDummy = 0;
    if (!nfc::mfcReseat() || !nfc::mfcInfo(tyDummy, atqa, sak, sec, blk, uid, sizeof(uid), tp, sizeof(tp))) {
        setErr(nfc::lastError());
        if (!s_err[0]) setErr("目标卡无响应,贴上要写的卡");
        return -1;
    }
    const bool sameCard = strcmp(uid, s_card.uid) == 0;
    Serial.printf("[mfc] write target uid=%s%s\n", uid, sameCard ? " (原卡)" : " (与存档不同)");

    int done = 0, fail = 0, skip = 0;
    for (uint8_t s = 0; s < s_card.sectors; s++) {
        const uint64_t m = 1ULL << s;
        const bool hasA = (s_card.haveA & m) != 0;
        const bool hasB = (s_card.haveB & m) != 0;
        if (!hasA && !hasB) continue;
        const uint8_t tb = trailerBlock(s);
        const uint8_t* key = hasA ? s_card.keyA[s] : s_card.keyB[s];
        const bool useB = !hasA;

        const uint8_t fb = firstBlockOf(s);
        for (uint8_t b = fb; b <= tb; b++) {
            if (b == 0) continue;                    // UID 块永不写
            if (b == tb && !withTrailers) continue;  // trailer 默认跳过
            if (!s_card.blkOk[b]) { skip++; continue; }

            bool ok = false;
            for (int retry = 0; retry < 2 && !ok; retry++) {
                if (retry) nfc::mfcReseat();
                ok = writeBlock(b, s_card.data + (size_t)b * 16, key, useB);
            }
            if (ok) {
                done++;
            } else {
                fail++;
                Serial.printf("[mfc] write blk %u FAIL\n", (unsigned)b);
            }
            if (tick) tick(ctx);
        }
    }

    Serial.printf("[mfc] writeAll done=%d fail=%d skip=%d%s\n", done, fail, skip,
                  withTrailers ? "" : " (trailer 未写)");
    // done==0 也要给个能看懂的原因，否则界面 toast 弹空串 = "按了没反应"
    if (done == 0)
        snprintf(s_err, sizeof(s_err), "没写成任何块 (fail=%d skip=%d)", fail, skip);
    else
        setErr("");
    return done;
}

// ── 存档 ─────────────────────────────────────────────────
static void makeName(const char* name, char* out, size_t n) {
    if (name && *name) {
        size_t i = 0;
        for (; name[i] && i + 1 < n; i++) {
            const char c = name[i];
            // 文件名只保留安全字符，中文/空格一律换掉
            out[i] = ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                      c == '_' || c == '-')
                         ? c
                         : '_';
        }
        out[i] = 0;
        if (i) return;
    }
    snprintf(out, n, "%s", s_card.uid[0] ? s_card.uid : "mfc");
}

static void hexKey(const uint8_t k[6], char out[13]) {
    snprintf(out, 13, "%02X%02X%02X%02X%02X%02X", k[0], k[1], k[2], k[3], k[4], k[5]);
}

bool save(const char* name) {
    if (!s_card.present) {
        setErr("no card");
        return false;
    }
    if (!capture::cardReady()) {
        setErr("no sd");
        return false;
    }
    if (!SD.exists(kDir)) SD.mkdir(kDir);

    char nm[32];
    makeName(name, nm, sizeof(nm));

    char path[64];
    snprintf(path, sizeof(path), "%s/%s.mfc", kDir, nm);
    File f = SD.open(path, FILE_WRITE);
    if (!f) {
        setErr("write fail");
        return false;
    }
    f.printf("N=%s\nT=%s\nU=%s\nQ=%04X\nS=%02X\nC=%u\nB=%u\nY=%u\n", nm, s_card.type, s_card.uid,
             s_card.atqa, s_card.sak, s_card.sectors, s_card.blocks, s_card.bytes);

    char hk[13];
    f.print("A=");
    for (int i = 0; i < s_card.sectors; i++) {
        if (i) f.print(",");
        if (s_card.haveA & (1ULL << i)) {
            hexKey(s_card.keyA[i], hk);
            f.print(hk);
        } else {
            f.print("-");
        }
    }
    f.println();
    f.print("K=");
    for (int i = 0; i < s_card.sectors; i++) {
        if (i) f.print(",");
        if (s_card.haveB & (1ULL << i)) {
            hexKey(s_card.keyB[i], hk);
            f.print(hk);
        } else {
            f.print("-");
        }
    }
    f.println();
    f.print("O=");
    for (int i = 0; i < s_card.blocks; i++) f.print(s_card.blkOk[i] ? '1' : '0');
    f.println();
    f.close();

    char p2[64];
    snprintf(p2, sizeof(p2), "%s/%s.mfd", kDir, nm);
    File g = SD.open(p2, FILE_WRITE);
    if (!g) {
        setErr("mfd fail");
        return false;
    }
    g.write(s_card.data, s_card.bytes);
    g.close();

    Serial.printf("[mfc] saved %s (%u keysA, %u keysB, %u bytes)\n", nm,
                  (unsigned)__builtin_popcountll(s_card.haveA), (unsigned)__builtin_popcountll(s_card.haveB),
                  s_card.bytes);
    return true;
}

// 扩展名大小写不敏感：FAT 上 8.3 短名可能回成 ".MFC"，
// 只认小写会把已有的 UID 壳存档整批漏掉。
static bool hasMfcExt(const char* nm) {
    const char* dot = strrchr(nm, '.');
    if (!dot) return false;
    return (dot[1] == 'm' || dot[1] == 'M') && (dot[2] == 'f' || dot[2] == 'F') &&
           (dot[3] == 'c' || dot[3] == 'C') && dot[4] == 0;
}

static int listFiles(char (*names)[40], int max) {
    if (!capture::cardReady()) return 0;
    if (!SD.exists(kDir)) return 0;
    File d = SD.open(kDir);
    if (!d) return 0;

    int n = 0;
    File f;
    while ((f = d.openNextFile()) && n < max) {
        const char* nm = f.name();
        if (nm && hasMfcExt(nm)) {
            const char* base = strrchr(nm, '/');
            base = base ? base + 1 : nm;
            snprintf(names[n], 40, "%s", base);
            // 去掉扩展名，界面上直接用名字
            char* dot = strrchr(names[n], '.');
            if (dot) *dot = 0;
            n++;
        }
        f.close();
    }
    d.close();

    for (int i = 1; i < n; i++) {
        char k[40];
        strcpy(k, names[i]);
        int j = i - 1;
        while (j >= 0 && strcmp(names[j], k) > 0) {
            strcpy(names[j + 1], names[j]);
            j--;
        }
        strcpy(names[j + 1], k);
    }
    return n;
}

int list(char (*names)[40], int max) { return listFiles(names, max); }

static bool parseKeys(const char* line, uint8_t (*keys)[6], uint64_t& mask, uint8_t sectors) {
    mask = 0;
    const char* p = line;
    for (int i = 0; i < sectors && *p; i++) {
        while (*p == ',') p++;
        if (*p == '-' || *p == 0) {
            while (*p && *p != ',') p++;
            continue;
        }
        if (strlen(p) < 12) break;
        char h[13];
        memcpy(h, p, 12);
        h[12] = 0;
        for (int b = 0; b < 6; b++) {
            char t[3] = {h[b * 2], h[b * 2 + 1], 0};
            keys[i][b] = (uint8_t)strtol(t, nullptr, 16);
        }
        mask |= 1ULL << i;
        p += 12;
        while (*p && *p != ',') p++;
    }
    return true;
}

bool load(int idx) {
    // 全部静态：Card 4.9KB + names 960B + line 640B 放栈上会撑爆 loopTask(8KB)。
    // 这几个函数只在主循环里调用，不存在并发重入。
    static char names[24][40];
    const int n = listFiles(names, 24);
    if (idx < 0 || idx >= n) {
        setErr("bad index");
        return false;
    }
    if (!capture::cardReady()) {
        setErr("no sd");
        return false;
    }

    char path[64];
    snprintf(path, sizeof(path), "%s/%s.mfc", kDir, names[idx]);
    File f = SD.open(path);
    if (!f) {
        setErr("open fail");
        return false;
    }

    static Card tmp;
    static char line[640];
    tmp = Card{};
    while (f.available()) {
        int len = f.readBytesUntil('\n', line, sizeof(line) - 1);
        line[len] = 0;
        while (len > 0 && (line[len - 1] == '\r' || line[len - 1] == ' ')) line[--len] = 0;
        if (len < 2) continue;

        const char* v = line + 2;
        switch (line[0]) {
            case 'N': break;
            case 'T': snprintf(tmp.type, sizeof(tmp.type), "%s", v); break;
            case 'U': snprintf(tmp.uid, sizeof(tmp.uid), "%s", v); break;
            case 'Q': tmp.atqa = (uint16_t)strtol(v, nullptr, 16); break;
            case 'S': tmp.sak = (uint8_t)strtol(v, nullptr, 16); break;
            case 'C': tmp.sectors = (uint8_t)atoi(v); break;
            case 'B': tmp.blocks = (uint8_t)atoi(v); break;
            case 'Y': tmp.bytes = (uint16_t)atoi(v); break;
            case 'O':
                for (int i = 0; i < tmp.blocks && v[i]; i++) tmp.blkOk[i] = (v[i] == '1');
                break;
            case 'A': parseKeys(v, tmp.keyA, tmp.haveA, tmp.sectors); break;
            case 'K': parseKeys(v, tmp.keyB, tmp.haveB, tmp.sectors); break;
            default: break;
        }
    }
    f.close();

    if (tmp.sectors == 0 || tmp.sectors > kMaxSectors || tmp.bytes == 0 || tmp.bytes > kMaxBytes) {
        setErr("bad file");
        return false;
    }

    char p2[64];
    snprintf(p2, sizeof(p2), "%s/%s.mfd", kDir, names[idx]);
    File g = SD.open(p2);
    if (!g) {
        setErr("mfd missing");
        return false;
    }
    const int rd = g.read(tmp.data, tmp.bytes);
    g.close();
    if (rd <= 0) {
        setErr("mfd empty");
        return false;
    }

    tmp.present = true;
    s_card = tmp;
    Serial.printf("[mfc] loaded %s: %u sectors, keysA=%u keysB=%u\n", names[idx],
                  (unsigned)s_card.sectors, (unsigned)__builtin_popcountll(s_card.haveA),
                  (unsigned)__builtin_popcountll(s_card.haveB));
    return true;
}

bool del(int idx) {
    static char names[24][40];
    const int n = listFiles(names, 24);
    if (idx < 0 || idx >= n) {
        setErr("bad index");
        return false;
    }
    char p[64];
    snprintf(p, sizeof(p), "%s/%s.mfc", kDir, names[idx]);
    SD.remove(p);
    snprintf(p, sizeof(p), "%s/%s.mfd", kDir, names[idx]);
    SD.remove(p);
    return true;
}

bool exportMfd() {
    if (!s_card.present) {
        setErr("no card");
        return false;
    }
    if (!capture::cardReady()) {
        setErr("no sd");
        return false;
    }
    if (!SD.exists(kDir)) SD.mkdir(kDir);
    char p[64];
    snprintf(p, sizeof(p), "%s/%s.mfd", kDir, s_card.uid[0] ? s_card.uid : "dump");
    File f = SD.open(p, FILE_WRITE);
    if (!f) {
        setErr("write fail");
        return false;
    }
    f.write(s_card.data, s_card.bytes);
    f.close();
    Serial.printf("[mfc] exported %s (%u B)\n", p, s_card.bytes);
    return true;
}

// ── 诊断 ─────────────────────────────────────────────────
void bench(int n) {
    if (!s_card.present || n <= 0) return;
    const uint8_t key[6] = {1, 2, 3, 4, 5, 6};
    const uint32_t t0 = millis();
    int done = 0;
    for (int i = 0; i < n; i++) {
        auth(0, key, false);
        if (!nfc::mfcReseat()) break;
        done++;
    }
    const uint32_t dt = millis() - t0;
    Serial.printf("MFC bench n=%d ok=%d total=%ums avg=%0.2fms\n", n, done, (unsigned)dt,
                  done ? (float)dt / done : 0.0f);
}

// ── 无卡自测 ─────────────────────────────────────────────
// 块 i 的第 j 字节固定为 (0xB0+i+j) & 0xFF，trailer 块用标准 FF..FF/FF078069。
// 这样任何一段数据错位、块号错位、字节序错位都能被 verify() 抓出来。
static void fillFakeBlock(uint8_t blk, uint8_t out[16]) {
    if (blk % 4 == 3) {
        static const uint8_t tr[16] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x07,
                                       0x80, 0x69, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
        memcpy(out, tr, 16);
        return;
    }
    for (int j = 0; j < 16; j++) out[j] = (uint8_t)(0xB0 + blk + j);
}

void fake() {
    s_card = Card{};
    s_err[0] = 0;
    s_card.present = true;
    s_card.typeCode = 0;
    s_card.atqa = 0x0004;
    s_card.sak = 0x08;
    snprintf(s_card.uid, sizeof(s_card.uid), "DE:AD:BE:EF");
    snprintf(s_card.type, sizeof(s_card.type), "MIFARE Classic 1K");
    s_card.sectors = 16;
    s_card.blocks = 64;
    s_card.bytes = 1024;
    for (int s = 0; s < s_card.sectors; s++) {
        memset(s_card.keyA[s], 0xFF, 6);
        memset(s_card.keyB[s], 0xFF, 6);
    }
    s_card.haveA = 0xFFFF;
    s_card.haveB = 0xFFFF;
    for (int b = 0; b < s_card.blocks; b++) {
        fillFakeBlock((uint8_t)b, s_card.data + (size_t)b * 16);
        s_card.blkOk[b] = 1;
    }
    Serial.printf("[mfc] fake %s %u sectors %u blocks\n", s_card.type, s_card.sectors, s_card.blocks);
}

int verify() {
    if (s_card.sectors != 16 || s_card.blocks != 64 || s_card.bytes != 1024) return -1;
    int bad = 0;
    uint8_t want[16];
    for (int b = 0; b < s_card.blocks; b++) {
        fillFakeBlock((uint8_t)b, want);
        if (memcmp(want, s_card.data + (size_t)b * 16, 16) != 0) bad++;
    }
    return bad;
}

}  // namespace mfc
