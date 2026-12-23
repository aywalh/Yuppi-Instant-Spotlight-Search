@echo off
rem Turns the pictures of scene.py into installer\film.mp4. Usage: film.cmd PICTURE_DIR   (needs ffmpeg)
rem Two references and four slices keep decoding cheap. Every part starts with a key frame, so the player can jump there at once.
ffmpeg -v error -y -framerate 60 -i "%~1\%%05d.png" ^
  -vf "scale=out_color_matrix=bt601:out_range=pc,format=yuvj420p" -color_range pc ^
  -c:v libx264 -preset veryslow -crf 20 -tune animation -bf 0 -x264-params "keyint=240:scenecut=0:ref=2:slices=4" ^
  -force_key_frames "expr:eq(n,0)+eq(n,150)+eq(n,390)+eq(n,690)+eq(n,930)+eq(n,1110)" -movflags +faststart "%~dp0film.mp4"
