# SEMCS: Smart Energy Monitoring and Control System

Sistem pemantauan dan kendali listrik per kamar untuk indekos berbasis ESP32, PZEM-004T, dan Firebase, beserta analisis keamanannya dengan model ancaman STRIDE.

Repositori ini adalah lampiran tugas akhir **"Analisis Keamanan dan Implementasi Sistem Monitoring Konsumsi Listrik Berbasis Internet of Things"**.

| | |
|---|---|
| Penulis | Ahmad Faizal Hanif (103032330105) |
| Program studi | S1 Teknologi Informasi, Fakultas Informatika, Universitas Telkom |
| Pembimbing | Dr. Ikke Dian Oktaviani, S.Kom., M.Kom. · Dr. Sidik Prabowo, S.T., M.T. |
| Tahun | 2026 |

## Gambaran sistem

![Diagram blok SEMCS](docs/diagram_blok.png)

Satu ESP32 membaca empat PZEM-004T melalui dua bus Modbus-RTU dan menggerakkan relay empat kanal. Data dikirim ke Firebase Realtime Database setiap 5 detik. Dasbor web dipakai pemilik untuk memantau dan mengendalikan keempat kamar, sedangkan penyewa hanya dapat melihat kamarnya sendiri. Listrik kamar dapat diputus secara manual, otomatis ketika daya melewati ambang, atau sesuai jadwal harian.

![Dasbor pemilik](05_Data_Eksperimen/bukti_pengujian/Dashboard%20final/Dashboard_01_halaman_penuh_admin_final.jpg)

## Hasil utama

Sistem dipasang dan diuji pada indekos empat kamar yang berpenghuni.

| Pengujian | Hasil |
|---|---|
| Akurasi tegangan (MAPE, n = 129) | 0,64% |
| Akurasi arus dan daya pada beban ≥ 100 W (MAPE) | 0,31% sampai 2,40% |
| Median latensi kendali pulang-pergi server (66 perintah) | 156 ms |
| Sampel tersimpan selama 24 hari | 97,6% |
| Uji fungsional Black Box | 10 dari 10 lulus |

Uji akses langsung ke basis data menunjukkan permintaan tanpa token dan permintaan penyewa ke kamar lain ditolak (HTTP 401). Risiko yang tersisa dan rekomendasinya dibahas di [`04_Program`](04_Program/README.md#catatan-keamanan).

## Isi repositori

| Folder | Isi |
|---|---|
| [`03_Referensi`](03_Referensi/README.md) | Daftar 25 referensi buku TA beserta tautan DOI atau URL |
| [`04_Program`](04_Program/README.md) | Firmware ESP32, dasbor web, aturan keamanan Firebase, dan panduan pemasangan |
| [`05_Data_Eksperimen`](05_Data_Eksperimen/README.md) | Data akurasi (MAPE), stabilitas, log relay, latensi, dan bukti pengujian |
| `docs` | Gambar untuk halaman ini |

```
SEMCS/
├── 03_Referensi/
├── 04_Program/
│   ├── dashboard/        dasbor web dan aturan Firebase
│   └── firmware/SEMCS/   firmware ESP32 (Arduino)
├── 05_Data_Eksperimen/
│   ├── akurasi_mape/
│   ├── stabilitas_log/
│   └── bukti_pengujian/
└── docs/
```

## Teknologi

ESP32 (Arduino core 3.3.x) · PZEM-004T v3.0 · Modbus-RTU · Firebase Realtime Database, Authentication, dan Hosting · HTML, CSS, JavaScript

## Publikasi

A. F. Hanif, I. D. Oktaviani, dan S. Prabowo, "Security Analysis and Implementation of an Internet of Things-Based Electricity Consumption Monitoring System," *6th International Conference on Intelligent Cybernetics Technology & Applications (ICICyTA)*, IEEE, 2026.

## Catatan privasi

Kredensial, konfigurasi proyek Firebase, alamat dasbor, dan alamat IP perangkat tidak dipublikasikan. Foto meter PLN, video pengujian, dan foto yang memperlihatkan isi kamar penghuni tidak disertakan.
