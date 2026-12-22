# Data Eksperimen SEMCS

Data pengujian tugas akhir *Analisis Keamanan dan Implementasi Sistem Monitoring Konsumsi Listrik Berbasis Internet of Things* (Ahmad Faizal Hanif, 103032330105). Seluruh pengujian dilakukan pada indekos empat kamar tempat sistem dipasang, Oktober sampai November 2026. Waktu dalam berkas JSON berupa epoch milidetik, sedangkan waktu dalam berkas CSV memakai WIB.

## akurasi_mape/

`data_mape.csv` berisi pasangan pembacaan wattmeter Tacklife MPM02 (`tack_V`, `tack_A`, `tack_W`) dan pembacaan dasbor SEMCS (`dash_V`, `dash_A`, `dash_W`) pada lima kondisi beban: tanpa beban (Kamar 3), ringan, sedang, berat, dan campuran (Kamar 4), 18 Oktober 2026 pukul 06.19 sampai 07.31 WIB. Data ini dipakai untuk Tabel 4.1 sampai Tabel 4.6 buku TA (n = 129; MAPE gabungan tegangan 0,64%, arus 4,66%, daya 9,19%; pada beban 100 W ke atas MAPE arus dan daya 0,31% sampai 2,40%).

## stabilitas_log/

| Berkas | Isi |
|---|---|
| `stabilitas_per_jam.csv` | Jumlah sampel, energi, daya rata-rata, dan daya maksimum per jam untuk keempat kamar (uji stabilitas malam 17 sampai 18 Oktober 2026, ideal 1.800 sampel per jam) |
| `rekaman_k3_AC_17-18okt.csv` | Rekaman pembacaan Kamar 3 saat AC menyala sepanjang malam |
| `riwayat_firebase.json` | Ekspor jalur `/semcs/riwayat` (riwayat per jam) |
| `log_firebase.json` | Ekspor jalur `/semcs/log` (log relay dengan sumber dashboard, ambang, dan jadwal) |
| `perangkat_firebase.json` | Ekspor jalur `/semcs/perangkat` (versi firmware, jumlah boot, alasan restart) |
| `uji_latensi_firebase.json` | Sesi latensi pertama (Kamar 3, 18 Oktober 2026, 10 perintah). Latensi satu jam server dihitung dari `logServer` dikurangi `dikirim` |

Sesi latensi kedua dan ketiga (28 Oktober dan 10 November 2026, 56 perintah) beserta data stabilitas 24 hari tidak tersimpan di arsip ini. Ringkasannya tercantum pada Tabel 4.8 dan subbab 4.3 buku TA.

## bukti_pengujian/

Tangkapan layar untuk sepuluh kasus uji Black Box (TC-01 sampai TC-10), uji jadwal harian, dan tampilan akhir dasbor. Demi keamanan, alamat dasbor dan alamat IP perangkat pada tangkapan layar ditutup kotak hitam, dan alamat IP pada `perangkat_firebase.json` diganti `disensor`. Video pengujian, foto meter PLN, dan foto panel di dinding tidak disertakan karena dapat memperlihatkan nomor meter atau isi kamar penghuni.
