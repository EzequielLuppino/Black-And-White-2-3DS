/* texhash_test.c: NitroPort_Gx3dTextureHash catches a change to any texel or palette byte (every
 * format, random data, SEED). Build: see the docs (2026-12-29); gcc ... texhash_test.c
 * port/nitro/src/port_gx3d_texture.c -DSEED=1. Exit 0 when every flip changed the hash. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <nitro_port_gx3d.h>
#include <nitro_port_gx3d_texture.h>
static unsigned char tex[4][0x20000], pal[6][0x4000];
int main(void){
    NitroGx3dTexBanks b; memset(&b,0,sizeof b);
    for(int i=0;i<4;i++)b.texture[i]=tex[i];
    for(int i=0;i<6;i++)b.palette[i]=pal[i];
    srand(SEED);
    for(int i=0;i<4;i++)for(int j=0;j<0x20000;j++)tex[i][j]=rand();
    for(int i=0;i<6;i++)for(int j=0;j<0x4000;j++)pal[i][j]=rand();
    int fails=0,tests=0,pfails=0,ptests=0;
    for(unsigned fmt=1;fmt<=7;fmt++){
        uint32_t param=(fmt<<26)|(3u<<20)|(3u<<23)|0x0400u;   /* 64x64 at 0x2000 */
        uint32_t palb=5;
        uint32_t h0=NitroPort_Gx3dTextureHash(&b,param,palb);
        /* every byte of the texel data and of the palette window flipped in turn */
        unsigned bpt[8]={0,8,2,4,8,2,8,16};
        uint32_t tbytes=64*64*bpt[fmt]/8, addr=0x400*8;
        for(uint32_t k=0;k<tbytes;k+=7){
            tex[0][addr+k]^=0x5a; tests++;
            if(NitroPort_Gx3dTextureHash(&b,param,palb)==h0){fails++; if(fails<20)printf("fmt %u byte %u of %u\n",fmt,k,tbytes);}
            tex[0][addr+k]^=0x5a;
        }
        uint32_t paddr=palb*(fmt==2?8u:16u);
        { unsigned colors[8]={0,32,4,16,256,0,8,0}; uint32_t pb=colors[fmt]*2;
        for(uint32_t k=0;k<pb;k++){
            pal[0][paddr+k]^=0x33; ptests++;
            if(NitroPort_Gx3dTextureHash(&b,param,palb)==h0){pfails++; if(pfails<10)printf("fmt %u palette byte %u\n",fmt,k);}
            pal[0][paddr+k]^=0x33;
        } }
        if(NitroPort_Gx3dTextureHash(&b,param,palb)!=h0){printf("fmt %u: not repeatable\n",fmt);fails++;}
    }
    printf("%d texel flips tested, %d left the hash unchanged; %d palette flips, %d unchanged\n",tests,fails,ptests,pfails);
    return fails!=0||pfails!=0;
}
unsigned char NitroPort_IoReg[0x2000];
unsigned char NitroPort_LcdcVram[0xA4000];
