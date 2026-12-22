/* SPDX-License-Identifier: LGPL-2.1-or-later
 * Copyright (C) 2026 defcom5-rockchip */
#include "h264.h"
#include <string.h>
#include <stdlib.h>
static const uint8_t *D; static size_t N, P;
static void take(void *o, size_t n){ uint8_t *b=o; for(size_t i=0;i<n;i++) b[i]= P<N ? D[P++] : 0; }
int LLVMFuzzerTestOneInput(const uint8_t *data,size_t size){
  D=data;N=size;P=0; uint8_t c[4]; take(c,4);
  VAPictureParameterBufferH264 *pp=malloc(sizeof *pp); take(pp,sizeof *pp); VAIQMatrixBufferH264 *iq=malloc(sizeof *iq); memset(iq,16,sizeof *iq); if(c[3]&1) take(iq,sizeof *iq);
#ifdef VALID
  pp->bit_depth_luma_minus8%=3; pp->bit_depth_chroma_minus8%=3; pp->num_ref_frames%=17; pp->picture_width_in_mbs_minus1%=512; pp->picture_height_in_mbs_minus1%=512;
  pp->seq_fields.bits.log2_max_frame_num_minus4%=13; pp->seq_fields.bits.log2_max_pic_order_cnt_lsb_minus4%=13; pp->seq_fields.bits.pic_order_cnt_type%=3; pp->seq_fields.bits.chroma_format_idc=1;
  pp->pic_init_qp_minus26%=27; pp->pic_init_qs_minus26%=27; pp->chroma_qp_index_offset%=13; pp->second_chroma_qp_index_offset%=13;
#endif
  size_t cap=(c[0]&1)?c[1]*8:2048; uint8_t *o=malloc(cap?cap:1); static const int prof[4]={77,100,110,66};
  h264_write_sps(o,cap,pp,prof[c[2]&3]); h264_write_pps(o,cap,pp,c[2]>>2,(c[3]&2)?iq:NULL,(c[3]&4)?12:0,c[1]&31,c[0]&31); h264_iq_is_flat(iq); free(o);
  size_t left=P<N?N-P:0; uint8_t *nal=malloc(left?left:1); memcpy(nal,D+(P<N?P:0),left); int st=0; h264_peek_pps_id(nal,left); h264_peek_ref_override(nal,left,pp,&st);
  o=malloc(left*2+4); emulation_prevent(nal,left,o,left+(c[1]&3)); free(o);
  free(nal);free(iq);free(pp); return 0; }
