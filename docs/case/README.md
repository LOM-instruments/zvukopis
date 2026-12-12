# The Zvukopis case

3D-printed cases for the Waveshare ESP32-S3-ePaper-3.97 board, one STL and
one exploded view per version. The case bolts to the board's standoffs with
four countersunk M2.5×6 bolts, hex or Torx. The bolts LOM supplies with its case are stainless steel (A2) with a Torx head, ISO 14581 (also sold as DIN 7991 TX), and need a T8 screwdriver. The build steps are on the
[project page](https://zvukopis.lom.audio/#build).

| Version | Date | Files | Notes |
|---|---|---|---|
| v1 | 2026-11-15 | [zvukopis-case-v1.stl](zvukopis-case-v1.stl), [zvukopis-case-v1.step](zvukopis-case-v1.step), [zvukopis-case-v1.png](zvukopis-case-v1.png) | The first case. Prints on an FDM or a resin printer. Comes with a STEP file for changing it. |

A new version gets the next number in both file names, a row here, and a row
in the case list on the project page (`docs/index.html`, the Build section,
by the title), where the 3D view and the parts list also name the file.
The exploded view is drawn from the STEP file by
`scripts/make_exploded_view.py`.
