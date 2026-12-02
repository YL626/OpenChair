# SHARK research inputs

- `source-sha256.txt`: checksum of the PDF read on 2026-12-02 (URL in docs/controllers/shark.md).
  The PDF and its extracted text are copyrighted and are not committed.
- `pdftext.py`: the standard-library extraction script used (`python3 -I pdftext.py <pdf>`); it
  prints page-separated text. Column layout is not preserved, which is why the shared 3/4 and 5/6
  tables need visual confirmation.
