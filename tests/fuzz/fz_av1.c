/* SPDX-License-Identifier: LGPL-2.1-or-later
 * Copyright (C) 2026 defcom5-rockchip */
#include "av1.h"
#include <string.h>
#include <stdlib.h>
/* one input = [flags][4 pictures' worth of VA params + ref info]; VALID clamps to what an AV1 parser can produce */
static const uint8_t *D; static size_t N, P;
static void take(void *o, size_t n){ uint8_t *b=o; for(size_t i=0;i<n;i++) b[i]= P<N ? D[P++] : 0; }
#ifdef VALID
static void clampv(VADecPictureParameterBufferAV1 *p){
  p->profile=0; p->seq_info_fields.fields.mono_chrome=0; p->bit_depth_idx&=1; p->seq_info_fields.fields.subsampling_x=1; p->seq_info_fields.fields.subsampling_y=1;
  p->order_hint_bits_minus_1&=7; p->order_hint &= (1u<<(p->order_hint_bits_minus_1+1))-1; p->primary_ref_frame&=7;
  for(int i=0;i<7;i++) p->ref_frame_idx[i]&=7;
  p->interp_filter%=5; p->cdef_damping_minus_3&=3; p->cdef_bits&=3; p->pic_info_fields.bits.large_scale_tile=0; p->pic_info_fields.bits.use_superres=0;
  if(p->pic_info_fields.bits.frame_type==3) p->pic_info_fields.bits.frame_type=1;
  for(int i=0;i<8;i++){p->cdef_y_strengths[i]&=63;p->cdef_uv_strengths[i]&=63; p->ref_deltas[i]=(int8_t)((p->ref_deltas[i]%64));}
  for(int i=0;i<2;i++) p->mode_deltas[i]%=64;
  int8_t *dq[]={&p->y_dc_delta_q,&p->u_dc_delta_q,&p->u_ac_delta_q,&p->v_dc_delta_q,&p->v_ac_delta_q}; for(int i=0;i<5;i++) *dq[i]%=64;
  p->filter_level[0]&=63;p->filter_level[1]&=63;p->filter_level_u&=63;p->filter_level_v&=63;
  static const int mx[8]={255,63,63,63,63,7,0,0};
  for(int i=0;i<8;i++)for(int j=0;j<8;j++){int v=p->seg_info.feature_data[i][j]; p->seg_info.feature_data[i][j]= j<5? v%(mx[j]+1) : (mx[j]?(v&mx[j]):0);}
  for(int r=0;r<7;r++){ p->wm[r].wmtype%=4; for(int i=0;i<6;i++){ int32_t base=(i%3==2)?65536:0; int32_t lim = i<2 ? 1<<20 : 8191; p->wm[r].wmmat[i]=base+(p->wm[r].wmmat[i]%lim);} for(int i=6;i<8;i++)p->wm[r].wmmat[i]=0; }
  p->film_grain_info.num_y_points%=15; p->film_grain_info.num_cb_points%=11; p->film_grain_info.num_cr_points%=11;
}
#endif
int LLVMFuzzerTestOneInput(const uint8_t *data,size_t size){
  D=data;N=size;P=0; static uint8_t out[1<<17]; static uint8_t tile[64]; Av1RefInfo refs[8]; memset(refs,0,sizeof refs);
  GstAV1SequenceHeaderOBU seq; int have=0;
  for(int pic=0;pic<4 && P<N;pic++){
    uint8_t c[4]; take(c,4); VADecPictureParameterBufferAV1 *pp=malloc(sizeof *pp); take(pp,sizeof *pp);
    pp->frame_width_minus1&=0x1fff; pp->frame_height_minus1&=0x1fff;
#ifdef VALID
    clampv(pp);
#endif
    if(!have || !av1_seq_matches(pp,&seq)){ if(av1_seq_from_va(pp,&seq)<0){free(pp);continue;} have=1; av1_write_seq_obu(&seq,out,256); }
    Av1RefInfo *r=malloc(sizeof refs); memcpy(r,refs,sizeof refs);          /* heap copy: ASan sees any overrun */
    GstAV1FrameHeaderOBU *fh=malloc(sizeof *fh);
    if(av1_frame_from_va(pp,&seq,r,c[0],fh)==0){
      static Av1Tile t[4096]; int n=pp->tile_cols*pp->tile_rows; if(n>4096)n=4096; for(int i=0;i<n;i++){t[i].data=tile;t[i].len=1+(c[1]&31);}
      size_t cap= (c[2]&1)? (size_t)c[3]*4 : sizeof out; uint8_t *o=malloc(cap?cap:1);
      av1_write_frame_obu(fh,&seq,t,n,o,cap); av1_write_show_existing(&seq,c[1]&7,fh->frame_type,o,cap); free(o);
      Av1RefInfo ni; av1_ref_from_frame(pp,fh,&ni); for(int i=0;i<8;i++) if(fh->refresh_frame_flags>>i&1) refs[i]=ni;
    }
    free(fh);free(r);free(pp);
  }
  return 0; }
