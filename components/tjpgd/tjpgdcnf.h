/* TJpgDec configuration for InkFrame: grayscale output, descaling on, fastest Huffman decoding. */
#pragma once
#define JD_SZBUF 4096
#define JD_FORMAT 2 /* 8-bit grayscale: the panel has no colour, so skip the colour conversion */
#define JD_USE_SCALE 1
#define JD_TBLCLIP 1
#define JD_FASTDECODE 2
#define JD_DEFAULT_HUFFMAN 0
/* The ESP32-S3 ROM has an older TJpgDec with the same symbol names; keep ours distinct. */
#define jd_prepare inkframe_jd_prepare
#define jd_decomp inkframe_jd_decomp
