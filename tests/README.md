# Test standalone dell'encoder GIF

Questi due file NON fanno parte della build per DSi (non metterli in `source/`,
altrimenti il loro `main()` va in conflitto con quello di `main.c`). Servono
solo a validare `gif_encoder.c` su PC, dove posso effettivamente compilare ed
eseguire senza il toolchain ARM/BlocksDS.

```sh
gcc -o test_gif test_gif.c ../source/gif_encoder.c -I../source
./test_gif
# genera /tmp/test.gif — aprilo con qualsiasi viewer per controllare a occhio

gcc -o test_stress test_gif_stress.c ../source/gif_encoder.c -I../source
./test_stress
# genera /tmp/test_stress.gif a 256x192 (risoluzione reale della fotocamera)
# con contenuto rumoroso, per stressare l'encoder oltre i limiti di larghezza
# codice LZW (256/512/1024/2048/4096 voci)
```

Entrambi ora usano `gif_build_adaptive_palette()` (palette a taglio mediano
calcolata dai frame stessi) prima di chiamare `gif_start()`, che ora richiede
la palette come parametro invece di usarne una fissa incorporata.

Entrambi sono già stati eseguiti e verificati con Pillow durante lo sviluppo:
le GIF prodotte si aprono e si decodificano correttamente su tutti i frame,
incluso il caso ad alta entropia a piena risoluzione. Questo convalida la
logica di `gif_encoder.c` in isolamento dal codice specifico DSi (fotocamera,
NDMA, FAT), che invece non ho potuto testare in questa sessione.
