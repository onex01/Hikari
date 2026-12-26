    .section .rodata
    .balign 16
    .global hikari_font_start, hikari_font_end
hikari_font_start:
    .incbin "../../assets/fonts/DejaVuSans.ttf"
hikari_font_end:
    .balign 16
    .global hikari_symbols_start, hikari_symbols_end
hikari_symbols_start:
    .incbin "../../assets/fonts/Symbola-ui.ttf"
hikari_symbols_end:
    .balign 16
    .global hikari_cjk_start, hikari_cjk_end
hikari_cjk_start:
    .incbin "../../assets/fonts/Droid-ui.ttf"
hikari_cjk_end:
