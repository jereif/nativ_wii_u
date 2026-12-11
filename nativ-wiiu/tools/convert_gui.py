#!/usr/bin/env python3
"""convert_gui.py (2026-12-11): the window over convert.py -- the player picks their game copy, their console's otp.bin and the
Vita firmware, and gets a Wii U channel (WUP) in a folder, with a progress bar; they copy it to the SD card and install it
themselves. Only the games convert.py offers (their packs' CONVERTER) can be converted. Spanish or English (the button at the
top). The first time, a notice (the games are unstable; a channel plays only on the console of its otp.bin) must be accepted,
or the program closes. The chosen paths, the language and the accepted notice are remembered in build/convert_gui.json (paths
only: never a file's contents). Start it with "Project Nativ - Wii U.bat", or: nativ/.venv/Scripts/pythonw.exe nativ-wiiu/tools/convert_gui.py"""
import json, locale, os, queue, subprocess, sys, threading
import tkinter as tk
from tkinter import filedialog, messagebox, ttk

HERE = os.path.dirname(os.path.abspath(__file__))
NWU = os.path.dirname(HERE)
NATIV = os.path.normpath(os.path.join(NWU, "..", "nativ"))
# the program's own Python when it comes as a release (make_release.py: bin/python beside nativ and nativ-wiiu), else the project's venv
BUNDLED = os.path.normpath(os.path.join(NWU, "..", "bin"))
PY = (os.path.join(BUNDLED, "python", "python.exe") if os.path.isfile(os.path.join(BUNDLED, "python", "python.exe"))
      else os.path.join(NATIV, ".venv", "Scripts", "python.exe") if os.name == "nt" else os.path.join(NATIV, ".venv", "bin", "python"))
SAVED = os.path.join(NWU, "build", "convert_gui.json")
sys.path.insert(0, HERE)
import convert  # noqa: E402  (the games it converts and the copy's title id)

UTF8 = dict(os.environ, PYTHONIOENCODING="utf-8")
NOWINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)
APP = "Project Nativ - Wii U"   # the program's name

T = {
    "es": dict(
        title="Project Nativ - Wii U", lang="English", files="1. Elegí tus archivos",
        game="Juego (carpeta ux0:app/<juego> copiada de tu Vita)", license="Licencia (opcional: work.bin o .rif, si la carpeta no la trae)",
        otp="otp.bin de tu Wii U (se queda en esta PC: firma el canal y lo deja jugable solo en tu consola)",
        fw="Firmware de la Vita (el archivo de actualización de Sony: PSVUPDAT.PUP o PSP2UPDAT.PUP)", fw_done=" (ya descifrado: no hace falta)", out="Carpeta donde dejar el canal",
        pick="Elegir...", found="2. Juego", convert="3. Convertir", go="Convertir", cancel="Cancelar", open="Abrir la carpeta del canal",
        waiting="Esperando", starting="Empezando...", all="Todos", license_t="Licencia", fw_t="Firmware",
        pick_game="Elegí la carpeta del juego.", no_sfo="Esa carpeta no tiene sce_sys/param.sfo: no parece una copia de un juego de Vita.",
        no_conv="{t}: este juego todavía no se puede convertir.", warn="aviso", coll=" -- es una colección: se arman {n} canales",
        e_game="Elegí la carpeta de un juego que se pueda convertir.", e_otp="Elegí el otp.bin de tu consola.",
        e_fw="Elegí el firmware de la Vita (PSVUPDAT.PUP).", err="Error: ", done="Listo: el canal está en ",
        ok="Canal listo. Copiá su carpeta a la carpeta install/ de la SD e instalalo en la Wii U con WUP Installer.",
        stopped="Se detuvo (código {rc})", ask_cancel="¿Cancelar la conversión? Lo ya hecho queda guardado y la próxima vez sigue desde ahí.",
        ask_quit="Hay una conversión en curso. ¿Cancelarla y salir?",
        n_title="Antes de empezar", accept="Aceptar", reject="Rechazar",
        notice=("Leé esto antes de usar el conversor:\n\n"
                "• Los juegos son experimentales e inestables: pueden cerrarse, colgarse, verse mal o andar lento.\n\n"
                "• Cada canal que armes funciona solamente en tu consola (la del otp.bin que elijas). En otra Wii U no arranca, "
                "así que no se puede compartir: cada persona tiene que convertir su propia copia del juego.\n\n"
                "• Usá solo juegos que compraste y tus propios archivos.\n\n"
                "Si aceptás, el conversor se abre. Si rechazás, se cierra.")),
    "en": dict(
        title="Project Nativ - Wii U", lang="Español", files="1. Pick your files",
        game="Game (the ux0:app/<game> folder copied from your Vita)", license="Licence (optional: work.bin or .rif, if the folder lacks one)",
        otp="Your Wii U's otp.bin (stays on this PC: it signs the channel and makes it playable only on your console)",
        fw="Vita firmware (Sony's update file: PSVUPDAT.PUP or PSP2UPDAT.PUP)", fw_done=" (already decrypted: not needed)", out="Folder to put the channel in",
        pick="Browse...", found="2. Game", convert="3. Convert", go="Convert", cancel="Cancel", open="Open the channel's folder",
        waiting="Waiting", starting="Starting...", all="All", license_t="Licence", fw_t="Firmware",
        pick_game="Pick the game's folder.", no_sfo="That folder has no sce_sys/param.sfo: it doesn't look like a copy of a Vita game.",
        no_conv="{t}: this game can't be converted yet.", warn="warning", coll=" -- a collection: {n} channels are made",
        e_game="Pick the folder of a game that can be converted.", e_otp="Pick your console's otp.bin.",
        e_fw="Pick the Vita firmware (PSVUPDAT.PUP).", err="Error: ", done="Done: the channel is in ",
        ok="Channel ready. Copy its folder to the SD card's install/ folder and install it on the Wii U with WUP Installer.",
        stopped="Stopped (code {rc})", ask_cancel="Cancel the conversion? What's done is kept, and next time it carries on from there.",
        ask_quit="A conversion is running. Cancel it and quit?",
        n_title="Before you start", accept="Accept", reject="Decline",
        notice=("Please read this before using the converter:\n\n"
                "• The games are experimental and unstable: they may close, freeze, look wrong or run slowly.\n\n"
                "• Every channel you make works only on your console (the one whose otp.bin you pick). It won't start on another "
                "Wii U, so it can't be shared: each person has to convert their own copy of the game.\n\n"
                "• Only use games you bought and your own files.\n\n"
                "If you accept, the converter opens. If you decline, it closes.")),
}


def note_for(note, lang):
    """a pack's note, "<Spanish> | <English>": the one in the window's language"""
    es, _, en = note.partition("|")
    return (en if lang == "en" and en.strip() else es).strip()


class App:
    def __init__(self, root, saved):
        self.root = root
        self.saved = saved
        self.lang = saved["lang"]
        self.q = queue.Queue()
        self.proc = None
        self.games = convert.tested()
        self.v = {k: tk.StringVar(value=saved.get(k, "")) for k in ("game", "license", "otp", "firmware", "out")}
        if not self.v["out"].get(): self.v["out"].set(os.path.join(NWU, "build", "converted"))
        self.v["game"].trace_add("write", lambda *_: self.detect())
        self.log_lines = []
        self.status_text, self.status_color, self.pct, self.can_open = None, "", 0, False
        root.minsize(760, 560)
        root.protocol("WM_DELETE_WINDOW", self.close)
        self.build()
        root.after(100, self.poll)

    def t(self, k, **kw):
        return T[self.lang][k].format(**kw) if kw else T[self.lang][k]

    # the whole window, in the current language (built again when it changes)
    def build(self):
        for w in self.root.winfo_children(): w.destroy()
        self.root.title(self.t("title"))
        pad = dict(padx=8, pady=3)
        bar = ttk.Frame(self.root); bar.pack(fill="x", padx=8, pady=(6, 0))
        ttk.Button(bar, text=self.t("lang"), command=self.switch).pack(side="right")

        f = ttk.LabelFrame(self.root, text=self.t("files")); f.pack(fill="x", **pad)
        self.row(f, 0, self.t("game"), "game", folder=True)
        self.row(f, 1, self.t("license"), "license", types=[(self.t("license_t"), "*.bin *.rif"), (self.t("all"), "*.*")])
        self.row(f, 2, self.t("otp"), "otp", types=[("otp.bin", "*.bin"), (self.t("all"), "*.*")])
        self.row(f, 3, self.t("fw") + (self.t("fw_done") if self.have_firmware() else ""), "firmware", types=[(self.t("fw_t"), "*.PUP"), (self.t("all"), "*.*")])
        self.row(f, 4, self.t("out"), "out", folder=True)
        f.columnconfigure(1, weight=1)

        g = ttk.LabelFrame(self.root, text=self.t("found")); g.pack(fill="x", **pad)
        self.found = ttk.Label(g, text="", wraplength=720, justify="left"); self.found.pack(fill="x", padx=6, pady=4)

        c = ttk.LabelFrame(self.root, text=self.t("convert")); c.pack(fill="both", expand=True, **pad)
        top = ttk.Frame(c); top.pack(fill="x", padx=6, pady=4)
        busy = self.proc is not None
        self.go = ttk.Button(top, text=self.t("go"), command=self.start, state="disabled" if busy else "normal"); self.go.pack(side="left")
        self.stop_b = ttk.Button(top, text=self.t("cancel"), command=self.stop, state="normal" if busy else "disabled"); self.stop_b.pack(side="left", padx=6)
        self.open_b = ttk.Button(top, text=self.t("open"), command=self.open_out, state="normal" if self.can_open else "disabled"); self.open_b.pack(side="left")
        self.bar = ttk.Progressbar(c, maximum=100, value=self.pct); self.bar.pack(fill="x", padx=6, pady=2)
        self.status = ttk.Label(c, text=self.status_text or self.t("waiting"), foreground=self.status_color); self.status.pack(fill="x", padx=6)
        lf = ttk.Frame(c); lf.pack(fill="both", expand=True, padx=6, pady=4)
        self.log = tk.Text(lf, height=12, wrap="none", font=("Consolas", 9))
        sb = ttk.Scrollbar(lf, command=self.log.yview); self.log.configure(yscrollcommand=sb.set)
        self.log.pack(side="left", fill="both", expand=True); sb.pack(side="right", fill="y")
        self.log.insert("end", "".join(l + "\n" for l in self.log_lines)); self.log.see("end"); self.log.configure(state="disabled")
        self.detect()

    def switch(self):
        self.lang = "en" if self.lang == "es" else "es"
        self.save()
        self.build()

    def row(self, f, r, label, key, folder=False, types=None):
        ttk.Label(f, text=label).grid(row=r * 2, column=0, columnspan=3, sticky="w", padx=4, pady=(4, 0))
        ttk.Entry(f, textvariable=self.v[key]).grid(row=r * 2 + 1, column=0, columnspan=2, sticky="ew", padx=4)
        ttk.Button(f, text=self.t("pick"), command=lambda: self.pick(key, folder, types)).grid(row=r * 2 + 1, column=2, padx=4)

    def pick(self, key, folder=False, types=None):
        cur = self.v[key].get()
        start = cur if os.path.isdir(cur) else os.path.dirname(cur) if cur else None
        p = filedialog.askdirectory(initialdir=start) if folder else filedialog.askopenfilename(initialdir=start, filetypes=types or [(self.t("all"), "*.*")])
        if p: self.v[key].set(os.path.normpath(p))

    @staticmethod
    def have_firmware():
        d = os.path.join(NATIV, "dump", "firmware")
        return os.path.isdir(d) and bool(os.listdir(d))

    def detect(self):
        if not hasattr(self, "found") or not self.found.winfo_exists(): return None
        p = self.v["game"].get()
        t = convert.sfo_title(p) if p and os.path.isdir(p) else None
        if not p: self.found.config(text=self.t("pick_game"), foreground="")
        elif not t: self.found.config(text=self.t("no_sfo"), foreground="#b00")
        else:
            mine = [g for g in self.games if g[1] == t]
            if not mine: self.found.config(text=self.t("no_conv", t=t), foreground="#b00")
            else:
                parts = []
                for _k, _t, n, note in mine:
                    nt = note_for(note, self.lang)
                    parts.append(n + (f" ({self.t('warn')}: {nt})" if nt else ""))
                many = self.t("coll", n=len(mine)) if len(mine) > 1 else ""
                self.found.config(text=f"{t}: " + "; ".join(parts) + many, foreground="#060")
        return t

    def say(self, line):
        self.log_lines.append(line)
        self.log.configure(state="normal"); self.log.insert("end", line + "\n"); self.log.see("end"); self.log.configure(state="disabled")

    def set_status(self, text, color=""):
        self.status_text, self.status_color = text, color
        self.status.config(text=text, foreground=color)

    def save(self):
        os.makedirs(os.path.dirname(SAVED), exist_ok=True)
        d = dict(self.saved, lang=self.lang, **{k: v.get() for k, v in self.v.items()})
        with open(SAVED, "w", encoding="utf-8") as f: json.dump(d, f, indent=1)
        self.saved = d

    def start(self):
        t = self.detect()
        if not t or not any(g[1] == t for g in self.games): messagebox.showerror(APP, self.t("e_game")); return
        if not os.path.isfile(self.v["otp"].get()): messagebox.showerror(APP, self.t("e_otp")); return
        if not self.have_firmware() and not os.path.isfile(self.v["firmware"].get()): messagebox.showerror(APP, self.t("e_fw")); return
        self.save()
        argv = [PY, os.path.join(HERE, "convert.py"), "--lang", self.lang, "--game", self.v["game"].get(), "--otp", self.v["otp"].get(), "--out", self.v["out"].get()]
        if self.v["license"].get(): argv += ["--license", self.v["license"].get()]
        if self.v["firmware"].get() and not self.have_firmware(): argv += ["--firmware", self.v["firmware"].get()]
        self.go.config(state="disabled"); self.stop_b.config(state="normal"); self.open_b.config(state="disabled"); self.can_open = False
        self.pct = 0; self.bar["value"] = 0; self.set_status(self.t("starting"))
        self.proc = subprocess.Popen(argv, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, encoding="utf-8", errors="replace", env=UTF8, creationflags=NOWINDOW)
        threading.Thread(target=self.reader, args=(self.proc,), daemon=True).start()

    def reader(self, proc):
        for line in proc.stdout: self.q.put(line.rstrip("\n"))
        self.q.put(("exit", proc.wait()))

    def poll(self):
        try:
            while True:
                m = self.q.get_nowait()
                if isinstance(m, tuple): self.finished(m[1]); continue
                if m.startswith("@@PROGRESS "):
                    _, pct, text = m.split(" ", 2); self.pct = float(pct); self.bar["value"] = self.pct; self.set_status(text)
                elif m.startswith("@@ERROR "): self.set_status(self.t("err") + m[8:], "#b00"); self.say("ERROR: " + m[8:])
                elif m.startswith("@@DONE "): self.set_status(self.t("done") + m[7:], "#060"); self.can_open = True; self.open_b.config(state="normal")
                elif m.startswith("@@GAMES "): pass
                else: self.say(m)
        except queue.Empty: pass
        self.root.after(100, self.poll)

    def finished(self, rc):
        self.proc = None
        self.go.config(state="normal"); self.stop_b.config(state="disabled")
        if rc == 0: self.pct = 100; self.bar["value"] = 100; messagebox.showinfo(APP, self.t("ok"))
        elif not (self.status_text or "").startswith(self.t("err")): self.set_status(self.t("stopped", rc=rc), "#b00")

    def kill(self):
        if os.name == "nt": subprocess.run(["taskkill", "/T", "/F", "/PID", str(self.proc.pid)], capture_output=True)
        else: self.proc.kill()

    def stop(self):
        if self.proc and messagebox.askyesno(APP, self.t("ask_cancel")): self.kill()

    def open_out(self):
        p = self.v["out"].get()
        if os.name == "nt": os.startfile(p)
        else: subprocess.run(["xdg-open", p])

    def close(self):
        if self.proc and not messagebox.askyesno(APP, self.t("ask_quit")): return
        if self.proc: self.kill()
        self.root.destroy()


def notice(root, saved):
    """the first time: the notice, Accept or Decline (closes the program). True when accepted."""
    lang = [saved["lang"]]
    answer = [False]
    d = tk.Toplevel(root); d.resizable(False, False); d.protocol("WM_DELETE_WINDOW", d.destroy)
    def fill():
        for w in d.winfo_children(): w.destroy()
        tt = T[lang[0]]
        d.title(APP + " - " + tt["n_title"])
        top = ttk.Frame(d); top.pack(fill="x", padx=12, pady=(10, 0))
        ttk.Button(top, text=tt["lang"], command=lambda: (lang.__setitem__(0, "en" if lang[0] == "es" else "es"), fill())).pack(side="right")
        ttk.Label(d, text=tt["notice"], wraplength=520, justify="left").pack(padx=16, pady=10)
        b = ttk.Frame(d); b.pack(pady=(0, 12))
        ttk.Button(b, text=tt["accept"], command=lambda: (answer.__setitem__(0, True), d.destroy())).pack(side="left", padx=8)
        ttk.Button(b, text=tt["reject"], command=d.destroy).pack(side="left", padx=8)
    fill()
    d.update_idletasks()
    d.geometry(f"+{(d.winfo_screenwidth() - d.winfo_width()) // 2}+{(d.winfo_screenheight() - d.winfo_height()) // 3}")
    d.grab_set(); d.focus_force()
    root.wait_window(d)
    saved["lang"] = lang[0]
    return answer[0]


def main():
    saved = {}
    try:
        with open(SAVED, encoding="utf-8") as f: saved = json.load(f)
    except (OSError, ValueError): pass
    if saved.get("lang") not in T:
        loc = (locale.getlocale()[0] or "").lower()
        saved["lang"] = "es" if loc.startswith(("es", "spanish")) else "en"
    root = tk.Tk()
    try: ttk.Style().theme_use("vista")
    except tk.TclError: pass
    if not saved.get("accepted"):
        root.withdraw()
        if not notice(root, saved): root.destroy(); return
        saved["accepted"] = True
        os.makedirs(os.path.dirname(SAVED), exist_ok=True)
        with open(SAVED, "w", encoding="utf-8") as f: json.dump(saved, f, indent=1)
        root.deiconify()
    App(root, saved)
    root.mainloop()


if __name__ == "__main__":
    main()
