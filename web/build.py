"""把 html/css/js 合成一個壓縮檔，內嵌到韌體裡。"""
import gzip, pathlib, sys
d = pathlib.Path(__file__).parent
h = (d / "index.html").read_text("utf-8")
h = h.replace('<link rel="stylesheet" href="style.css">', "<style>" + (d / "style.css").read_text("utf-8") + "</style>")
h = h.replace('<script src="app.js"></script>', "<script>" + (d / "app.js").read_text("utf-8") + "</script>")
assert "style.css" not in h and 'src="app.js"' not in h
pathlib.Path(sys.argv[1]).write_bytes(gzip.compress(h.encode(), 9, mtime=0))
