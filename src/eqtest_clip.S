// For builds with -DSPEAKER_EQ_TEST (audio.h): the music the speaker EQ comparison plays. The clip is not in the
// repository: put your own at measurments/eqtest-clip.raw, 16-bit mono at 48 kHz without a header, 40 s or so.
// After changing the clip, remove .pio/build/<env>/src/eqtest_clip.S.o: the build does not notice it by itself
#ifdef SPEAKER_EQ_TEST
    .section .rodata.eqclip,"a"
    .global eqClipStart
    .global eqClipEnd
    .align 4
eqClipStart:
    .incbin "measurments/eqtest-clip.raw"
eqClipEnd:
#endif
