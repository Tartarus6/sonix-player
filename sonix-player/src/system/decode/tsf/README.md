# TinySoundFont and TinyMidiLoader - third-party

`tsf.h` (TinySoundFont v0.9) and `tml.h` (TinyMidiLoader v0.7) by
**Bernhard Schelling**, MIT licence - the full text is at the top of each file
and stays there.

    https://github.com/schellingb/TinySoundFont
    commit a3621a19c6504885cd9583e6e26c35bc954fc8ec (2026-11-17)

Both are single-header C libraries. The implementation is compiled once, in
`../mididec.c`, which is the only file that includes them.

## Why these

They are plain C with no dependencies, they are small enough to read, and they
cover what a MIDI player needs: TinyMidiLoader turns a standard MIDI file into
a list of timed events, TinySoundFont renders those events with an SF2
SoundFont. With stb_vorbis, which the player already carries for `.ogg`, they
read SF3 SoundFonts (Ogg Vorbis samples) as well. FluidSynth would sound a
little better (modulators, a finer reverb), at many times the size.

## Local changes

`tml.h` is byte for byte the upstream one. `tsf.h` has the changes below,
every one of them marked `Sonix` in the source. With the effect sends left
NULL, what it renders is upstream's to within a float's rounding (measured:
the difference is 70-80 dB below the music).

**Effect sends**, so that `../midifx.c` can add reverb and chorus:

* The SF2 generators 15 and 16 (ChorusEffectsSend, ReverbEffectsSend), which
  upstream skips, are read into the region.
* Each channel keeps CC91 (reverb) and CC93 (chorus), starting at the GS
  power-on values 40 and 0, and a change reaches the notes already sounding.
* A voice's send is its region's plus its channel's, capped at 100%.
* When `tsf->reverbIn` / `tsf->chorusIn` point at mono buffers during a render
  (interleaved stereo output only), every voice also adds itself into them,
  scaled by its send. Both are NULL by default and after `tsf_copy()`.

**Memory.** Upstream converts every sample to float on load and keeps the
chunk it read them from until the end of the load: a font took three times
its size. Here the samples stay 16-bit, as in the file, and are scaled as they
are read. A font with no compressed samples keeps the very buffer its sample
chunk was read into -- its own size in memory and nothing more; an SF3's
samples are decoded to 16-bit (stb_vorbis's output clipped to the range).
Measured on a 6 MB GM font: 17.8 MB before, 6.6 MB after.

**Speed**, measured on the MIPS32 target by counting instructions:

* The interleaved-stereo inner loop (`tsf_sonix_render_interleaved`) keeps
  the read position as 32.32 fixed point instead of a double converted to an
  index and back every sample, runs the low-pass in single precision, folds
  the 16-bit scaling into the gains, and has a loop per combination of filter
  and sends so that none of them tests either per sample.
* `pow`/`powf`, taken for every voice every 64 samples (pitch, gain, envelope
  steps), go to the polynomial versions in `fastmath.h` through upstream's own
  `TSF_POW`/`TSF_POWF` hooks.
* A note in its release is let go once it is below -80 dBFS, instead of being
  rendered to the end of its envelope.

**Robustness.** Upstream follows the indices a SoundFont gives without
checking them, and a damaged file walks it outside its arrays (found by
fuzzing, the same in the upstream version):

* `tsf_hydra_valid()` checks every preset, bag, instrument and sample index
  before the presets are loaded; a font that fails is not loaded.
* An SF3 sample whose data lies outside the sample chunk is skipped, as
  upstream already skipped one that is not Ogg.
* Interpolation does not read past the last sample of the font.

What the libraries lack otherwise is made up for in `../mididec.c`:

* TinyMidiLoader keeps no text events, so the song's name, a karaoke file's
  `@T` lines and an `.rmi`'s INFO list are read there directly.
* TinyMidiLoader allocates each track at the length its header declares
  without checking the allocation; `clamp_track_lengths()` cuts every declared
  length to what the file holds before the file is handed over.

## Known limits

* Big-endian processors would need the 16-bit samples swapped on load; the
  player's targets are little-endian.

* No SoundFont modulators beyond the defaults.
* Files with SMPTE timing (rare) are refused.
