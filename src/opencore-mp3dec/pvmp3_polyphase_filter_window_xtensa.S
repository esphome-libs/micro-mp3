/*
 * microMP3 addition (not upstream OpenCore): the polyphase synthesis window,
 * pvmp3_polyphase_filter_window(), hand-scheduled for Xtensa (ESP32, ESP32-S3).
 * Bit-identical to the C version in pvmp3_polyphase_filter_window.cpp, which
 * builds instead on every other target (see pvmp3_polyphase_filter_window_xtensa.h).
 *
 * void pvmp3_polyphase_filter_window(int32 *synth_buffer, int16 *outPcm, int32 numChannels)
 *   a2 = synth_buffer, a3 = outPcm, a4 = numChannels (1 or 2)
 *
 * Same arithmetic as the C: each product is MULSH ((int64)a * b >> 32), the
 * sums are int32 starting at 0x24 (0x28 for the j = 0 sum1: the rounding term
 * 0x20 plus the truncation bias the C version explains), and each output is
 * CLAMPS(sum >> 6, 15).
 * Integer addition wraps, so accumulating the products in a different order
 * changes nothing.
 *
 * Where the time goes: each of the 15 outputs pairs (j = 1..15) is 32 products,
 * each needing a data load, a window load, a MULSH and an add. The C build
 * runs out of registers and spills one sum to the stack. Here both sums, all
 * pointers and five temporaries stay in registers (a0 is saved to the stack
 * to make the fifth), and the schedule issues each half-group's four MULSHes
 * back to back, then folds the products into the sums while it loads the next
 * half-group's operands, so no instruction waits on a load or a multiply.
 *
 * The j loop body is longer than LOOP's 256-byte reach, so the assembler
 * expands the LOOP into its long form (an extra literal for the end address
 * and an ISYNC), a few cycles once per call. Inside the loop a0 holds data,
 * so a backtrace taken there shows no valid caller.
 *
 * STORE_BARRIER follows every store (see the header).
 *
 * l32i offsets stop at 1020 bytes and the taps span 1920, so each of pt_1 and
 * pt_2 has a second pointer 1024 bytes on.
 *
 * Registers in the j loop:
 *   a2  pt_1 = synth_buffer + 16 + j      a6  pt_1 + 256 words
 *   a7  pt_2 = synth_buffer + 16 - j      a8  pt_2 + 256 words
 *   a9  window coefficients (16 per j)    a10 sum1, a11 sum2
 *   a3  &outPcm[j * nch]                  a5  &outPcm[(32 - j) * nch]
 *   a4  output step, 2 * nch bytes
 *   a12 a13 a14 a15 a0  operands and products, roles rotating per half-group
 */

#include "pvmp3_polyphase_filter_window_xtensa.h"

#if defined(PVMP3_POLYPHASE_WINDOW_XTENSA)

    .section .text.pvmp3_polyphase_filter_window, "ax", @progbits
    .literal_position
    .align  4
    .global pvmp3_polyphase_filter_window
    .type   pvmp3_polyphase_filter_window, @function
pvmp3_polyphase_filter_window:
    entry   a1, 32
    s32i    a0, a1, 0               /* a0 becomes a temporary; restored at the end */
    STORE_BARRIER
    s32i    a3, a1, 4               /* outPcm, for outPcm[0] at the end */
    STORE_BARRIER
    slli    a4, a4, 1               /* output step: 2 * nch bytes */
    slli    a5, a4, 5
    add.n   a5, a5, a3
    sub     a5, a5, a4              /* &outPcm[31 * nch] */
    add.n   a3, a3, a4              /* &outPcm[nch] */
    addi    a7, a2, 60              /* pt_2 for j = 1: synth_buffer + 15 */
    addmi   a8, a7, 1024
    addi    a2, a2, 68              /* pt_1 for j = 1: synth_buffer + 17 */
    addmi   a6, a2, 1024
    movi    a9, pqmfSynthWin

    /* Operands of the first half-group of j = 1 */
    l32i    a12, a2, 0
    l32i    a13, a8, 896
    l32i.n  a14, a9, 0
    l32i.n  a15, a9, 4

    movi    a0, 15
    loop    a0, .Lwindow_j_end
    /* group 0, t1/t3 */
    mulsh   a0, a12, a14
    mulsh   a14, a13, a14
    mulsh   a12, a12, a15
    mulsh   a15, a13, a15
    l32i    a13, a6, 768
    addi    a10, a0, 36             /* sum1 = 0x24 + first product */
    l32i    a0, a7, 128
    addi    a11, a14, 36            /* sum2 = 0x24 + first product */
    l32i.n  a14, a9, 8
    add.n   a11, a11, a12
    sub     a10, a10, a15
    l32i.n  a15, a9, 12
    /* group 0, t2/t4 */
    mulsh   a12, a0, a14
    mulsh   a14, a13, a14
    mulsh   a0, a0, a15
    mulsh   a15, a13, a15
    l32i    a13, a8, 640
    add.n   a10, a10, a12
    l32i    a12, a2, 256
    sub     a11, a11, a14
    l32i.n  a14, a9, 16
    add.n   a11, a11, a0
    add.n   a10, a10, a15
    l32i.n  a15, a9, 20
    /* group 1, t1/t3 */
    mulsh   a0, a12, a14
    mulsh   a14, a13, a14
    mulsh   a12, a12, a15
    mulsh   a15, a13, a15
    l32i    a13, a6, 512
    add.n   a10, a10, a0
    l32i    a0, a7, 384
    add.n   a11, a11, a14
    l32i.n  a14, a9, 24
    add.n   a11, a11, a12
    sub     a10, a10, a15
    l32i.n  a15, a9, 28
    /* group 1, t2/t4 */
    mulsh   a12, a0, a14
    mulsh   a14, a13, a14
    mulsh   a0, a0, a15
    mulsh   a15, a13, a15
    l32i    a13, a8, 384
    add.n   a10, a10, a12
    l32i    a12, a2, 512
    sub     a11, a11, a14
    l32i.n  a14, a9, 32
    add.n   a11, a11, a0
    add.n   a10, a10, a15
    l32i.n  a15, a9, 36
    /* group 2, t1/t3 */
    mulsh   a0, a12, a14
    mulsh   a14, a13, a14
    mulsh   a12, a12, a15
    mulsh   a15, a13, a15
    l32i    a13, a6, 256
    add.n   a10, a10, a0
    l32i    a0, a7, 640
    add.n   a11, a11, a14
    l32i.n  a14, a9, 40
    add.n   a11, a11, a12
    sub     a10, a10, a15
    l32i.n  a15, a9, 44
    /* group 2, t2/t4 */
    mulsh   a12, a0, a14
    mulsh   a14, a13, a14
    mulsh   a0, a0, a15
    mulsh   a15, a13, a15
    l32i    a13, a8, 128
    add.n   a10, a10, a12
    l32i    a12, a2, 768
    sub     a11, a11, a14
    l32i.n  a14, a9, 48
    add.n   a11, a11, a0
    add.n   a10, a10, a15
    l32i.n  a15, a9, 52
    /* group 3, t1/t3 */
    mulsh   a0, a12, a14
    mulsh   a14, a13, a14
    mulsh   a12, a12, a15
    mulsh   a15, a13, a15
    l32i    a13, a6, 0
    add.n   a10, a10, a0
    l32i    a0, a7, 896
    add.n   a11, a11, a14
    l32i.n  a14, a9, 56
    add.n   a11, a11, a12
    sub     a10, a10, a15
    l32i.n  a15, a9, 60
    /* group 3, t2/t4 */
    mulsh   a12, a0, a14
    mulsh   a14, a13, a14
    mulsh   a0, a0, a15
    mulsh   a15, a13, a15
    addi    a2, a2, 4
    addi    a6, a6, 4
    addi    a7, a7, -4
    addi    a8, a8, -4
    addi    a9, a9, 64
    l32i    a13, a8, 896
    add.n   a10, a10, a12
    l32i    a12, a2, 0
    sub     a11, a11, a14
    l32i.n  a14, a9, 0
    add.n   a11, a11, a0
    add.n   a10, a10, a15
    l32i.n  a15, a9, 4
    /* round, saturate, store; step the output pointers */
    srai    a10, a10, 6
    srai    a11, a11, 6
    clamps  a10, a10, 15
    clamps  a11, a11, 15
    s16i    a10, a3, 0
    STORE_BARRIER
    s16i    a11, a5, 0
    STORE_BARRIER
    add.n   a3, a3, a4
    sub     a5, a5, a4
.Lwindow_j_end:

    /*
     * j = 0: sum1 = 16 taps at synth_buffer[16 + 128m + {0, 32, 64, 96}],
     *        sum2 =  8 taps at synth_buffer[16 + 128m + {16, 80}], m = 0..3.
     * The loop left pt_2 at synth_buffer and a9 at this part's 24 coefficients.
     */
    addi    a2, a7, 64
    addmi   a6, a2, 1024
    l32i    a12, a2, 0
    l32i.n  a13, a9, 0
    l32i    a14, a2, 128
    mulsh   a12, a12, a13
    l32i.n  a15, a9, 4
    l32i    a0, a2, 64
    mulsh   a14, a14, a15
    l32i.n  a5, a9, 8
    addi    a10, a12, 40            /* j = 0 sum1 starts at 0x28 */
    l32i    a7, a2, 256
    mulsh   a0, a0, a5
    l32i.n  a8, a9, 12
    add.n   a10, a10, a14
    l32i    a12, a2, 384
    mulsh   a7, a7, a8
    l32i.n  a13, a9, 16
    addi    a11, a0, 36             /* j = 0 sum2 starts at 0x24 */
    l32i    a14, a2, 320
    mulsh   a12, a12, a13
    l32i.n  a15, a9, 20
    add.n   a10, a10, a7
    l32i    a0, a2, 512
    mulsh   a14, a14, a15
    l32i.n  a5, a9, 24
    add.n   a10, a10, a12
    l32i    a7, a2, 640
    mulsh   a0, a0, a5
    l32i.n  a8, a9, 28
    add.n   a11, a11, a14
    l32i    a12, a2, 576
    mulsh   a7, a7, a8
    l32i.n  a13, a9, 32
    add.n   a10, a10, a0
    l32i    a14, a2, 768
    mulsh   a12, a12, a13
    l32i.n  a15, a9, 36
    add.n   a10, a10, a7
    l32i    a0, a2, 896
    mulsh   a14, a14, a15
    l32i.n  a5, a9, 40
    add.n   a11, a11, a12
    l32i    a7, a2, 832
    mulsh   a0, a0, a5
    l32i.n  a8, a9, 44
    add.n   a10, a10, a14
    l32i    a12, a6, 0
    mulsh   a7, a7, a8
    l32i.n  a13, a9, 48
    add.n   a10, a10, a0
    l32i    a14, a6, 128
    mulsh   a12, a12, a13
    l32i.n  a15, a9, 52
    add.n   a11, a11, a7
    l32i    a0, a6, 64
    mulsh   a14, a14, a15
    l32i.n  a5, a9, 56
    add.n   a10, a10, a12
    l32i    a7, a6, 256
    mulsh   a0, a0, a5
    l32i.n  a8, a9, 60
    add.n   a10, a10, a14
    l32i    a12, a6, 384
    mulsh   a7, a7, a8
    l32i    a13, a9, 64
    add.n   a11, a11, a0
    l32i    a14, a6, 320
    mulsh   a12, a12, a13
    l32i    a15, a9, 68
    add.n   a10, a10, a7
    l32i    a0, a6, 512
    mulsh   a14, a14, a15
    l32i    a5, a9, 72
    add.n   a10, a10, a12
    l32i    a7, a6, 640
    mulsh   a0, a0, a5
    l32i    a8, a9, 76
    add.n   a11, a11, a14
    l32i    a12, a6, 576
    mulsh   a7, a7, a8
    l32i    a13, a9, 80
    add.n   a10, a10, a0
    l32i    a14, a6, 768
    mulsh   a12, a12, a13
    l32i    a15, a9, 84
    add.n   a10, a10, a7
    l32i    a0, a6, 896
    mulsh   a14, a14, a15
    l32i    a5, a9, 88
    add.n   a11, a11, a12
    l32i    a7, a6, 832
    mulsh   a0, a0, a5
    l32i    a8, a9, 92
    add.n   a10, a10, a14
    mulsh   a7, a7, a8
    add.n   a10, a10, a0
    add.n   a11, a11, a7
    srai    a10, a10, 6
    srai    a11, a11, 6
    clamps  a10, a10, 15
    clamps  a11, a11, 15
    l32i    a12, a1, 4
    s16i    a10, a12, 0             /* outPcm[0] */
    STORE_BARRIER
    s16i    a11, a3, 0              /* outPcm[16 * nch]: where the loop left a3 */
    STORE_BARRIER
    l32i    a0, a1, 0
    retw.n

    .size   pvmp3_polyphase_filter_window, . - pvmp3_polyphase_filter_window

#endif
