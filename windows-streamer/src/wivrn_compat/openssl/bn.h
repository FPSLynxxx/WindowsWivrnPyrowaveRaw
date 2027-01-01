#pragma once
struct bignum_st;
typedef struct bignum_st BIGNUM;
struct evp_md_ctx_st;
typedef struct evp_md_ctx_st EVP_MD_CTX;

inline int BN_num_bytes(const BIGNUM *) { return 0; }
inline BIGNUM * BN_new() { return nullptr; }
