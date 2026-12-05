#!/data/data/com.termux/files/usr/bin/bash
# Boxmy server musik untuk Termux. Pasang sekali:  bash boxmy_termux.sh pasang
# Jalankan:  bash boxmy_termux.sh       Berhenti: Ctrl+C (atau ketik exit lalu geser notifikasi Termux)
cd "$(dirname "$0")"
if [ "$1" = "pasang" ]; then
  pkg update -y && pkg install -y python nodejs-lts termux-api ffmpeg
  pip install -U "yt-dlp[default]"
  echo "Selesai. Jalankan: bash boxmy_termux.sh"; exit 0
fi
export BOXMY_WAKE=demand      # kunci CPU hanya saat ada lagu; ganti always bila permintaan sering terlewat
# WiFi rumah (bukan hotspot HP): jalankan dengan  BOXMY_BEACON=1 bash boxmy_termux.sh  agar C3 menemukan server otomatis
python boxmy_yt_server.py
