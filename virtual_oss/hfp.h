/* HFP Audio Gateway backend for virtual_oss (see hfp.c) */
#ifndef _VIRTUAL_OSS_HFP_H_
#define _VIRTUAL_OSS_HFP_H_
struct voss_backend;
int hfp_match(const char *);
int hfp_open(struct voss_backend *, int, const char *, int, int *, int *);
#endif
