/* SPDX-License-Identifier: LGPL-2.1-or-later
 * Copyright (C) 2026 defcom5-rockchip */
#include "hevc.h"
#include <string.h>
#include <stdlib.h>
static const uint8_t *D; static size_t N, P;
static void take(void *o, size_t n){ uint8_t *b=o; for(size_t i=0;i<n;i++) b[i]= P<N ? D[P++] : 0; }
int LLVMFuzzerTestOneInput(const uint8_t *data,size_t size){
  D=data;N=size;P=0; uint8_t c[4]; take(c,4);
  VAPictureParameterBufferHEVC *pp=malloc(sizeof *pp); take(pp,sizeof *pp); uint8_t rl[2][15]; take(rl,30);
  VAIQMatrixBufferHEVC *iq=malloc(sizeof *iq); memset(iq,16,sizeof *iq); if(c[3]&1) take(iq,sizeof *iq);
#ifdef VALID   /* what an HEVC parser accepts; the slice bytes stay arbitrary: they come from the file */
  pp->pic_fields.bits.chroma_format_idc=1; pp->pic_fields.bits.separate_colour_plane_flag=0; pp->bit_depth_luma_minus8%=3; pp->bit_depth_chroma_minus8%=3;
  pp->pic_width_in_luma_samples=8+pp->pic_width_in_luma_samples%8185; pp->pic_height_in_luma_samples=8+pp->pic_height_in_luma_samples%8185;
  pp->log2_max_pic_order_cnt_lsb_minus4%=13; pp->sps_max_dec_pic_buffering_minus1%=16; pp->log2_min_luma_coding_block_size_minus3%=4;
  pp->log2_diff_max_min_luma_coding_block_size%=(4-pp->log2_min_luma_coding_block_size_minus3); pp->log2_min_transform_block_size_minus2%=4; pp->log2_diff_max_min_transform_block_size%=4;
  pp->num_tile_columns_minus1%=20; pp->num_tile_rows_minus1%=22; pp->num_extra_slice_header_bits%=3; pp->init_qp_minus26%=27; pp->pps_cb_qp_offset%=13; pp->pps_cr_qp_offset%=13;
  pp->pps_beta_offset_div2%=7; pp->pps_tc_offset_div2%=7; pp->num_short_term_ref_pic_sets%=65; pp->num_long_term_ref_pic_sps%=33; pp->num_ref_idx_l0_default_active_minus1%=15; pp->num_ref_idx_l1_default_active_minus1%=15;
  pp->CurrPic.pic_order_cnt/=2; for(int i=0;i<15;i++) pp->ReferenceFrames[i].pic_order_cnt/=2;
#endif
  uint8_t *b=malloc(4096); size_t cap=(c[0]&1)?c[1]*8:4096; uint8_t *o=malloc(cap?cap:1);
  hevc_write_vps(o,cap,pp,c[2]&1); hevc_write_sps(o,cap,pp,c[2]&1); hevc_write_pps(o,cap,pp,c[2]>>2,(c[3]&2)?iq:NULL); free(o); free(b);
  size_t left=P<N?N-P:0; uint8_t *nal=malloc(left?left:1); memcpy(nal,D+(P<N?P:0),left);
  hevc_peek_pps_id(nal,left);
  uint32_t off = left ? 1 + (((uint32_t)c[0]<<8|c[1]) % (left+2)) : c[1]; size_t oc=left+1024, ds=0; o=malloc(oc);
  int r=hevc_rewrite_slice_rps(nal,left,pp,rl,off,o,oc,&ds); if(r>0 && (ds>left || (size_t)r>oc)) abort();
  free(o);free(nal);free(iq);free(pp); return 0; }
