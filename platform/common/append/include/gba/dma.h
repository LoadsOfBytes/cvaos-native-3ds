/* DMA register writes do nothing by themselves here: perform the transfer. */
#ifndef CVAOS_DMA_APPEND
#define CVAOS_DMA_APPEND
void Platform_DmaSet(int channel, u32 src, u32 dst, u32 cnt);
#undef DMA_SET
#define DMA_SET(channel, src, dst, cnt)                                        \
    {                                                                          \
        Platform_DmaSet(channel, (u32)(src), (u32)(dst), (u32)(cnt));          \
    }
#endif
