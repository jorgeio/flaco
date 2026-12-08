flaco: FLAC encoder benchmark for Windows (commit @COMMIT@)
====================================================

What it does
  Takes a folder of lossless music (.flac or .wav), and for each track runs our encoder at
  every level (0 to 10, plain build and AVX2 build), flac.exe at every level, and FLACCL and
  FFmpeg if they are there. It measures processor time, time on the clock and file size, and
  it decodes every file again with flac.exe and compares it with the source, sample for sample.
  Our encoder and flac.exe are also run on 2 threads, on 4, and on as many as the PC has
  logical processors (-j), at a few levels: there the time on the clock is what counts.

Steps
  1. Unpack this zip into a normal folder (not inside the zip viewer).
  2. Download flac 1.5.0 for Windows from https://xiph.org/flac/download.html and unpack it
     into the tools folder. Any folder layout is fine: flac.exe is looked for by name, and the
     64-bit one is taken.
  3. Optional, for the FLACCL comparison: unpack CUETools into the tools folder as well
     (CUETools.FLACCL.cmd.exe is looked for by name). Optional: put ffmpeg.exe there too.
  4. Drag a music folder onto run.bat, or in a command window:
         run.bat "D:\Music\Some folder"
     Use music other than the 72 tracks the encoder was tuned on if you can. Tracks from that
     set are recognised and marked, so a mix is fine too.
  5. Send back the file results\winbench-....json (summary.txt is the same thing to read).

How long
  By default 40 tracks are used, spread evenly over the folder. Level 10 is slow on purpose,
  so count on one to two minutes per track. A stopped run keeps the tracks it finished.
      run.bat -max 10 "folder"        a quick first try
      run.bat -max 0 "folder"         every track
      run.bat -reps 3 "folder"        three runs each, the least time counts (steadier)
      run.bat -only ours-avx2 "folder"    only the encoder lines with that text in the name
  For steady times: plugged in, nothing heavy running, power plan on best performance.

What is in the results file
  Processor name, Windows build, flac version, and per track: sample rate, bits, channels,
  length, and per encoder the bytes and times. No file names, no folder names, no audio.

What is in this zip
  bin\flaco.exe        our encoder, plain x86-64 build
  bin\flaco-avx2.exe   the same source built for AVX2 processors (writes the same bytes)
  bench.exe, run.bat     the runner
  encoders.txt           the command lines that are run; edit freely
  tuned.txt              fingerprints (not audio) of the 72 tuning tracks
  src\                   the source of everything above, and BUILD.txt with the commands

  The programs are not signed, so Windows may ask before it runs them the first time.
  No music and no other people's programs are in here.

FLACCL
  Its two command lines in encoders.txt are a best guess. If FLACCL does not accept them, the
  run goes on without it and its message is in the results file.
