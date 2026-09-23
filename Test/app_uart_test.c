/**
 * @file app_uart_test.c
 * @brief app/app_uart.c 的分帧单元测试：不接硬件就能验证半包 / 粘包 / 重同步 / 边界。
 *
 * 为什么需要它：分帧是「状态机 + 字节边界」的活，接真设备调试成本极高 ——
 * 半包和粘包的时序在真串口上无法精确复现，而这里可以逐字节喂、一次喂两帧。
 *
 * 三块覆盖：
 *   postRead  —— 上行分帧（半包 / 粘包 / 垃圾 / 假帧头 / 边界 / 二进制安全）
 *   preWrite  —— 下行组帧（字节比对 / 输入校验 / id 宽度对齐 / 重叠搬移）
 *   round-trip —— preWrite 的输出喂回 postRead，必须完全还原
 *
 * ⚠️ 帧格式在这里独立写死一份（见下面的 T_ 宏）。改了 app_uart.c 顶部的协议规格
 *    而忘了同步这里时，测试会失败 —— 这是故意的。
 */
#include "app_uart.h"
#include "log/log.h"
#include <stdio.h>
#include <string.h>

/* ── 帧格式：与 app_uart.c 顶部的协议规格保持一致 ── */
#define T_HEADER "\xAA\x55"     /* 固定帧头 */
#define T_HEADER_LEN 2
#define T_PAYLOAD_OFFSET 3      /* payload 起点 = 帧头 + 长度字段 */
#define T_ID_LEN 2              /* 设备 id 固定占 2 字节 */
#define T_CONN_TYPE 1           /* 上行 JSON 的 conn_type */
#define T_WIRE_MAX 124          /* 钩子出口上限 */

static int pass = 0;
static int fail = 0;

#define CHECK(cond, name)                                         \
    do {                                                          \
        if (cond) { pass++; printf("  [PASS] %s\n", name); }      \
        else { fail++; printf("  [FAIL] %s  (line %d)\n", name, __LINE__); } \
    } while (0)

/** 组一帧：帧头 + 长度 + id(2) + 消息体 */
static int mk_frame(const unsigned char *id2, const unsigned char *msg,
                    int msg_len, unsigned char *out)
{
    int total = T_PAYLOAD_OFFSET + T_ID_LEN + msg_len;
    out[0] = T_HEADER[0];
    out[1] = T_HEADER[1];
    out[2] = (unsigned char)(total - 3); /* 长度字段 = payload 长度 */
    memcpy(out + 3, id2, T_ID_LEN);
    memcpy(out + T_PAYLOAD_OFFSET + T_ID_LEN, msg, msg_len);
    return total;
}

/** 上行分帧：postRead 相关用例 */
static void test_postRead(void)
{
    const unsigned char ID[2] = {0x01, 0x02};
    const unsigned char MSG[3] = {0x61, 0x62, 0x63};
    unsigned char f[512];
    unsigned char g[512];
    char out[256];
    int n, r, i;

    printf("\n── postRead：上行分帧 ──\n");

    /* 1. 完整单帧 */
    app_uart_reset();
    n = mk_frame(ID, MSG, 3, f);
    r = app_uart_postRead((char *)f, n);
    CHECK(r == 8, "完整单帧 -> 返回 3+2+3=8");
    CHECK((unsigned char)f[0] == T_CONN_TYPE && (unsigned char)f[1] == 2 &&
              (unsigned char)f[2] == 3,
          "3 字节头: conn_type / id_len / msg_len 正确");
    CHECK(memcmp(f + 3, "\x01\x02\x61\x62\x63", 5) == 0,
          "id+msg 逐字节正确（且是原地写回）");

    /* 2. 逐字节喂：半包 */
    app_uart_reset();
    n = mk_frame(ID, MSG, 3, f);
    for (i = 0; i < n - 1; i++)
    {
        r = app_uart_postRead((char *)f + i, 1);
        if (r != 0)
        {
            break;
        }
    }
    CHECK(r == 0, "逐字节喂：前 n-1 次都返回 0（半包）");
    r = app_uart_postRead((char *)f + n - 1, 1);
    CHECK(r == 8, "逐字节喂：最后一字节才切出完整帧");

    /* 3. 粘包 + drain：一次调用只返回一帧，剩下的靠 len=0 榨 */
    app_uart_reset();
    n = mk_frame(ID, (const unsigned char *)"XY", 2, f);
    n += mk_frame(ID, (const unsigned char *)"ZW", 2, f + n);
    r = app_uart_postRead((char *)f, n);
    CHECK(r == 7 && memcmp(f + 5, "XY", 2) == 0, "粘包：第一次返回第 1 帧");
    r = app_uart_postRead(out, 0); /* drain：没有新字节 */
    CHECK(r == 7 && memcmp(out + 5, "ZW", 2) == 0, "粘包：drain 榨出第 2 帧");
    r = app_uart_postRead(out, 0);
    CHECK(r == 0, "榨干后再 drain 返回 0");

    /* 4. 前导垃圾 */
    app_uart_reset();
    memcpy(f, "GARBAGE", 7);
    n = mk_frame(ID, MSG, 3, f + 7);
    r = app_uart_postRead((char *)f, 7 + n);
    CHECK(r == 8 && memcmp(f + 3, "\x01\x02\x61\x62\x63", 5) == 0,
          "前导垃圾被丢弃，帧正确切出");

    /* 5. 二进制安全：msg 含 0x00 */
    app_uart_reset();
    n = mk_frame(ID, (const unsigned char *)"\x00\x41\x00", 3, f);
    r = app_uart_postRead((char *)f, n);
    CHECK(r == 8 && memcmp(f + 3, "\x01\x02\x00\x41\x00", 5) == 0,
          "msg 含 0x00 原样透传");

    /* 6. 二进制安全：msg 里含假帧头，按长度切帧不受骗 */
    app_uart_reset();
    n = mk_frame(ID, (const unsigned char *)"\xAA\x55", 2, f);
    r = app_uart_postRead((char *)f, n);
    CHECK(r == 7 && (unsigned char)f[5] == 0xAA && (unsigned char)f[6] == 0x55,
          "msg 里含假帧头 AA55，不影响切帧");

    /* 7. 假帧头 + 重同步：声称整帧 4 字节，装不下 id */
    app_uart_reset();
    f[0] = 0xAA; f[1] = 0x55; f[2] = 0x01; f[3] = 0x99;
    n = 4 + mk_frame(ID, MSG, 3, f + 4);
    r = app_uart_postRead((char *)f, n);
    CHECK(r == 8, "假帧头：丢掉假帧后重同步，切出后面的真帧");

    /* 8. 长度字节 0x80 的符号陷阱（旧 app_bt.c 在此段错误） */
    app_uart_reset();
    f[0] = 0xAA; f[1] = 0x55; f[2] = 0x80; /* 长度 128 -> 整帧 131，超过出口上限 */
    memset(f + 3, 0x00, 128);
    n = 3 + 128 + mk_frame(ID, MSG, 3, f + 131);
    r = app_uart_postRead((char *)f, n);
    CHECK(r == 8 && memcmp(f + 3, "\x01\x02\x61\x62\x63", 5) == 0,
          "长度 0x80：不越界不崩，丢掉超长帧后切出真帧");

    /* 9. 边界：msg 119 -> 正好 124；msg 120 -> 绝不返回 125 */
    app_uart_reset();
    memset(g, 0x5A, 119);
    n = mk_frame(ID, g, 119, f);
    r = app_uart_postRead((char *)f, n);
    CHECK(r == T_WIRE_MAX, "边界：msg 119 字节 -> 正好返回 124（不越界）");

    app_uart_reset();
    memset(g, 0x5A, 120);
    n = mk_frame(ID, g, 120, f);
    r = app_uart_postRead((char *)f, n);
    CHECK(r == 0, "超限：msg 120 字节 -> 丢弃，绝不返回 125");

    /* 10. 空帧：0 是「半包」的保留值，不能拿来表示空消息 */
    app_uart_reset();
    f[0] = 0xAA; f[1] = 0x55; f[2] = 0x00;
    r = app_uart_postRead((char *)f, 3);
    CHECK(r == 0, "空帧被丢弃，永不返回 0 长度消息");

    /* 11. 抗污染：2000 字节无帧头垃圾，不越界且之后仍能正常切帧 */
    app_uart_reset();
    memset(f, 0x11, 512);
    for (i = 0; i < 4; i++)
    {
        app_uart_postRead((char *)f, 512);
    }
    n = mk_frame(ID, MSG, 3, f);
    r = app_uart_postRead((char *)f, n);
    CHECK(r == 8, "2000 字节垃圾：不越界，之后仍能正常切帧");
}

/** 下行组帧：preWrite 相关用例 */
static void test_preWrite(void)
{
    char in[256];
    int r, k;

    printf("\n── preWrite：下行组帧 ──\n");

    /* 1. 正常组帧，逐字节比对 */
    in[0] = 1; in[1] = 2; in[2] = 3;
    memcpy(in + 3, "\x01\x02\x61\x62\x63", 5);
    r = app_uart_preWrite(in, 8);
    CHECK(r == 8 && memcmp(in, "\xAA\x55\x05\x01\x02\x61\x62\x63", 8) == 0,
          "组帧字节完全正确");

    /* 2. round-trip：组出来的帧喂回 postRead，必须还原出相同 id/msg
          ⚠️ 性价比最高的一个用例 —— UART_LEN_ADJUST 之类配错，单看一个方向
          都「挺正常」，一喂回去立刻现原形 */
    app_uart_reset();
    r = app_uart_postRead(in, r);
    CHECK(r == 8 && memcmp(in + 3, "\x01\x02\x61\x62\x63", 5) == 0,
          "round-trip：preWrite 输出喂回 postRead，id/msg 完全还原");

    /* 3. 输入不自洽：data[1]=5, data[2]=200, len=10（旧代码在此越界读） */
    memset(in, 0, sizeof(in));
    in[0] = 1; in[1] = 5; in[2] = (char)200;
    CHECK(app_uart_preWrite(in, 10) == -1,
          "长度不自洽 -> -1（含 0xC8 符号陷阱）");

    /* 4. len 太短 */
    CHECK(app_uart_preWrite(in, 2) == -1, "len < 3 -> -1");

    /* 5. 组帧后超过出口上限 */
    memset(in, 0, sizeof(in));
    in[0] = 1; in[1] = 2; in[2] = (char)123;
    CHECK(app_uart_preWrite(in, 3 + 2 + 123) == -1,
          "组帧超过 UART_WIRE_MAX -> -1");

    /* 6. id 宽度：0~2 左补零；3 以上超宽丢帧（不能截断 —— 会投错设备）
          期望帧： AA 55 04 <id0> <id1> 4C 4D
          id_len=0 -> 00 00 | 1 -> 00 AA（左补零，低字节在右）| 2 -> AA BB */
    {
        int ok = 1;
        for (k = 0; k <= 4; k++)
        {
            unsigned char want[7] = {0xAA, 0x55, 0x04, 0x00, 0x00, 'L', 'M'};
            if (k == 1)
            {
                want[4] = 0xAA; /* 左补零 */
            }
            if (k >= 2)
            {
                want[3] = 0xAA;
                want[4] = 0xBB;
            }
            memset(in, 0xEE, sizeof(in)); /* 填脏：确认没有残留影响 */
            in[0] = 1; in[1] = (char)k; in[2] = 2;
            memcpy(in + 3, "\xAA\xBB\xCC\xDD", 4);
            memcpy(in + 3 + k, "LM", 2);
            r = app_uart_preWrite(in, 3 + k + 2);
            if (k > T_ID_LEN)
            {
                if (r != -1)
                {
                    printf("       id_len=%d -> r=%d（应 -1）\n", k, r);
                    ok = 0;
                }
                continue;
            }
            if (r != 7 || memcmp(in, want, 7) != 0)
            {
                printf("       id_len=%d -> r=%d, 实得 %02X %02X %02X %02X %02X %02X %02X\n",
                       k, r, (unsigned char)in[0], (unsigned char)in[1],
                       (unsigned char)in[2], (unsigned char)in[3],
                       (unsigned char)in[4], (unsigned char)in[5],
                       (unsigned char)in[6]);
                ok = 0;
            }
        }
        CHECK(ok, "id_len 0~2 左补零 / 3~4 超宽丢帧");
    }

    /* 7. 就地组帧的核心风险：消息体跨过与自身重叠的区域搬家。
          id_len<2 时消息体右移（源在目标左边），id_len=2 时原地不动 */
    {
        int ok = 1;
        for (k = 0; k <= T_ID_LEN && ok; k++)
        {
            memset(in, 0xEE, sizeof(in));
            in[0] = 1; in[1] = (char)k; in[2] = 100;
            memset(in + 3, 0xAA, 4);
            memset(in + 3 + k, 'x', 100); /* 消息体 100 个 'x' */
            r = app_uart_preWrite(in, 3 + k + 100);
            if (r != 105 || (unsigned char)in[0] != 0xAA ||
                (unsigned char)in[1] != 0x55 || (unsigned char)in[2] != 102)
            {
                printf("       id_len=%d -> r=%d, 帧头 %02X %02X %02X\n", k, r,
                       (unsigned char)in[0], (unsigned char)in[1],
                       (unsigned char)in[2]);
                ok = 0;
                break;
            }
            for (int i = 0; i < 100; i++)
            {
                if (in[5 + i] != 'x')
                {
                    printf("       id_len=%d -> msg[%d]=%02X（应为 'x'）\n", k, i,
                           (unsigned char)in[5 + i]);
                    ok = 0;
                    break;
                }
            }
        }
        CHECK(ok, "消息体跨重叠区搬家，方向正确、内容完整");
    }
}

int main(void)
{
    /* 只放 error 级日志：分帧用例里大量故意触发的丢帧会在 debug 级刷屏 */
    log_set_level(LOG_ERROR);

    test_postRead();
    test_preWrite();

    printf("\n%s  PASS %d  /  FAIL %d\n", fail ? "✗" : "✓", pass, fail);
    return fail ? 1 : 0;
}
