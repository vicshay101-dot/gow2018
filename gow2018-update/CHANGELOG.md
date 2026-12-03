# Update gow2018-update
- Mitiga crash SIGABRT (Scudo) em VideoCore::Image::FindView desativando GOW3_DRAW_PIPE ate lock/drain no TextureCache.
- Aumenta orcamento do Texture Cache para evitar eviction prematura em 1305 MiB.
- Reduz stalls de readback sincrono e adiciona 17 offsets de AOT miss coletados no log.
- Define TU_DEBUG=sysmem para estabilidade de iluminacao no Adreno 735.
