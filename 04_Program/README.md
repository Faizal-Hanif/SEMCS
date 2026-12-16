# Program SEMCS (Smart Energy Monitoring and Control System)

Kode sumber tugas akhir *Analisis Keamanan dan Implementasi Sistem Monitoring Konsumsi Listrik Berbasis Internet of Things* (Ahmad Faizal Hanif, 103032330105, S1 Teknologi Informasi, Fakultas Informatika, Universitas Telkom).

SEMCS memantau dan mengendalikan listrik empat kamar indekos. Satu ESP32 membaca empat PZEM-004T melalui dua bus Modbus-RTU dan menggerakkan relay empat kanal. Firebase Realtime Database dipakai untuk pesan dua arah, penyimpanan, autentikasi, dan aturan akses per jalur, sedangkan dasbor web ditayangkan dari Firebase Hosting.

## Isi folder

| Berkas | Keterangan |
|---|---|
| `firmware/SEMCS/SEMCS.ino` | Firmware ESP32 versi 2.1.0 (versi yang diuji pada buku TA) |
| `firmware/SEMCS/secrets.h.example` | Contoh berkas kredensial. Salin menjadi `secrets.h` lalu isi nilainya |
| `dashboard/index.html` | Dasbor web satu halaman (HTML, CSS, JavaScript, Firebase Web SDK) |
| `dashboard/database.rules.json` | Aturan keamanan Firebase Realtime Database (peran pemilik, penyewa, perangkat) |
| `dashboard/firebase.json` | Konfigurasi Firebase Hosting dan Database |
| `dashboard/.firebaserc.example` | Contoh pengaturan proyek Firebase. Salin menjadi `.firebaserc` |

Kredensial asli (password Wi-Fi portal, akun Firebase perangkat, password OTA, dan konfigurasi proyek Firebase) sengaja tidak disertakan.

Sistem ini berjalan di mikrokontroler, sehingga tidak ada berkas EXE. Basis data berupa Firebase Realtime Database di awan. Struktur datanya dijelaskan di bawah, dan contoh ekspor datanya ada di folder `05_Data_Eksperimen`.

## Perangkat keras

| Kamar | Bus UART (RX/TX) | Alamat PZEM | Pin relay |
|---|---|---|---|
| 1 | Bus 1 (GPIO18/19) | 0x01 | GPIO27 (IN1) |
| 2 | Bus 1 (GPIO18/19) | 0x02 | GPIO26 (IN2) |
| 3 | Bus 2 (GPIO16/17) | 0x03 | GPIO25 (IN3) |
| 4 | Bus 2 (GPIO16/17) | 0x04 | GPIO33 (IN4) |

Komponen: ESP32 DevKit V1, 4 modul PZEM-004T 100 A dengan CT, modul relay 4 kanal 30 A 5 V (SLA-05VDC-SL-C, aktif tinggi, kamar dipasang pada kontak COM-NC), catu daya 5 V 2 A dengan sekering 1 A.

## Menyusun dan mengunggah firmware

1. Pasang Arduino IDE dengan inti ESP32 versi 3.3.x.
2. Pasang pustaka: PZEM004Tv30 1.2.1, WiFiManager 2.0.17, Firebase ESP Client 4.4.17. ArduinoOTA dan Preferences sudah termasuk inti ESP32.
3. Salin `secrets.h.example` menjadi `secrets.h` di folder yang sama, lalu isi nilainya.
4. Pilih board ESP32 Dev Module dengan Partition Scheme "No FS 4MB (2MB APP x2)" agar pembaruan OTA dapat dipakai.
5. Unggah melalui USB untuk pertama kali. Saat pertama menyala, ESP32 membuka portal Wi-Fi "SEMCS-Setup" untuk memilih jaringan.

## Menyiapkan Firebase dan dasbor

1. Buat proyek Firebase, aktifkan Authentication (Email/Password), Realtime Database, dan Hosting.
2. Isi konfigurasi proyek pada `dashboard/index.html` (bagian `firebaseConfig`) dan salin `.firebaserc.example` menjadi `.firebaserc`.
3. Buat akun untuk perangkat dan pengguna, lalu isi profil peran di `/users/{uid}` dengan `role` bernilai `pemilik`, `penyewa`, atau `device`. Akun penyewa juga diberi `kamar` (misalnya `k3`).
4. Terapkan aturan dan dasbor dengan Firebase CLI: `firebase deploy --only database,hosting`.

## Struktur data

| Jalur | Penulis | Isi |
|---|---|---|
| `/semcs/kamar/kN` | ESP32 | Tegangan, arus, daya, energi, frekuensi, faktor daya (tiap 5 s) |
| `/semcs/kendali/listrik/kN` | Dasbor, ESP32 | `true` menyala, `false` diputus |
| `/semcs/kendali/ambang/kN` | Dasbor | Batas daya dalam watt, 0 berarti tanpa batas |
| `/semcs/kendali/jadwal/kN` | Dasbor | `aktif`, jam mati, jam nyala |
| `/semcs/riwayat/kN/YYYYMMDDHH` | ESP32 | Energi akhir jam, daya rata-rata, daya maksimum, jumlah sampel |
| `/semcs/log/{id}` | ESP32 | Waktu, kamar, keadaan, sumber perintah, daya |
| `/semcs/perangkat` | ESP32 | Waktu online, versi, jumlah boot, alasan restart, sinyal |
| `/semcs/tarif` | Dasbor | Tarif listrik Rp/kWh |
| `/users/{uid}` | Pemilik | Peran dan nomor kamar penyewa |

## Catatan keamanan

Analisis STRIDE pada buku TA menemukan bahwa jalur pembaruan firmware (ArduinoOTA dan halaman `/update` WiFiManager) menerima firmware tanpa tanda tangan dari jaringan lokal. Untuk pemasangan nyata, matikan pembaruan melalui jaringan setelah instalasi atau gunakan pembaruan bertanda tangan, batasi akun perangkat hanya pada jalur yang dibutuhkan, serta aktifkan flash encryption dan secure boot.
