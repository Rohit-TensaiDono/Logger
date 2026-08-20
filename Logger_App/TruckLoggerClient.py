#!/usr/bin/env python3
# TruckLogger Client GUI (v2.4)
# - Mirrors dashboard controls: Download CSV, Reset Logs, Cal Air, Cal Fresh, Set RTC = My Time
# - Auto-connect to AP, auto-download logs on first connect
# - Separate Temp/RH plots with translucent freshness shading
# - Threshold fields + over-threshold duration summary
# - Prints ALL errors to terminal

import os, time, threading, queue, subprocess, platform, traceback, webbrowser
from datetime import datetime

import requests
import tkinter as tk
from tkinter import ttk, messagebox, filedialog

from matplotlib.backends.backend_tkagg import FigureCanvasTkAgg
from matplotlib.figure import Figure

ESP_SSID = "TruckLogger"
ESP_IP = "192.168.4.1"
BASE_URL = f"http://{ESP_IP}"
POLL_STATUS_MS = 2000

SHADE = {
    "fresh":          ("#00aa00", 0.12),   # translucent green
    "spoiling":       ("#cc3333", 0.12),   # translucent red
    "likely spoiled": ("#8B4513", 0.14),   # translucent brown
}

def log(*args):
    print("[TruckLogger]", *args, flush=True)

def run_cmd(cmd):
    try:
        proc = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, shell=False)
        return proc.returncode, proc.stdout, proc.stderr
    except Exception as e:
        log("CMD EXC:", e); traceback.print_exc(); return 1, "", str(e)

def scan_for_ssid():
    sysname = platform.system()
    if sysname == "Windows":
        rc, out, _ = run_cmd(["netsh","wlan","show","networks","mode=Bssid"])
        return rc==0 and ESP_SSID.lower() in out.lower()
    elif sysname == "Darwin":
        airport = "/System/Library/PrivateFrameworks/Apple80211.framework/Versions/Current/Resources/airport"
        if not os.path.exists(airport): return False
        rc, out, _ = run_cmd([airport,"-s"])
        return rc==0 and ESP_SSID in out
    else:
        rc, out, _ = run_cmd(["nmcli","-t","-f","SSID","dev","wifi","list"])
        return rc==0 and any(line.strip()==ESP_SSID for line in out.splitlines())

def connect_to_ssid():
    sysname = platform.system()
    if sysname == "Windows":
        rc, out, err = run_cmd(["netsh","wlan","connect", f'name="{ESP_SSID}"'])
        if rc==0: return True, "Connected (Windows)."
        profile_xml = "<?xml version=\"1.0\"?>\n" \
                      "<WLANProfile xmlns=\"http://www.microsoft.com/networking/WLAN/profile/v1\">\n" \
                      f"  <name>{ESP_SSID}</name>\n" \
                      "  <SSIDConfig><SSID><name>" + ESP_SSID + "</name></SSID></SSIDConfig>\n" \
                      "  <connectionType>ESS</connectionType><connectionMode>auto</connectionMode>\n" \
                      "  <MSM><security><authEncryption>\n" \
                      "    <authentication>open</authentication><encryption>none</encryption><useOneX>false</useOneX>\n" \
                      "  </authEncryption></security></MSM>\n" \
                      "</WLANProfile>\n"
        tmp = os.path.join(os.getcwd(), "trucklogger_open.xml")
        try:
            with open(tmp,"w",encoding="utf-8") as f: f.write(profile_xml)
            run_cmd(["netsh","wlan","add","profile",f'filename="{tmp}"',"user=all"])
            rc, out, err = run_cmd(["netsh","wlan","connect", f'name="{ESP_SSID}"'])
            return (rc==0), (out or err or "Connect attempt finished.")
        finally:
            try: os.remove(tmp)
            except Exception: pass
    elif sysname == "Darwin":
        rc, out, err = run_cmd(["networksetup","-setairportnetwork","Wi-Fi",ESP_SSID])
        return (rc==0), (out or err or "")
    else:
        rc, out, err = run_cmd(["nmcli","dev","wifi","connect",ESP_SSID])
        return (rc==0), (out or err or "")

def have_link_to_esp():
    try:
        r = requests.get(f"{BASE_URL}/status", timeout=2)
        return r.status_code==200
    except Exception:
        return False

class NetWorker(threading.Thread):
    def __init__(self, ui_queue, auto_connect=True):
        super().__init__(daemon=True)
        self.ui_queue = ui_queue; self.auto_connect = auto_connect
        self.stop_event = threading.Event()
    def stop(self): self.stop_event.set()
    def run(self):
        while not self.stop_event.is_set():
            try:
                if have_link_to_esp():
                    self.ui_queue.put(("net", {"state":"connected","msg":"ESP reachable"}))
                    time.sleep(2); continue
                self.ui_queue.put(("net", {"state":"scanning","msg":"Scanning for SSID..."}))
                if not scan_for_ssid():
                    time.sleep(5); continue
                self.ui_queue.put(("net", {"state":"found","msg":"SSID found. Connecting..."}))
                if not self.auto_connect:
                    time.sleep(3); continue
                ok, msg = connect_to_ssid()
                self.ui_queue.put(("net", {"state":"connecting","msg":msg}))
                for _ in range(15):
                    if self.stop_event.is_set(): break
                    time.sleep(1)
                    if have_link_to_esp():
                        self.ui_queue.put(("net", {"state":"connected","msg":"ESP reachable"})); break
            except Exception as e:
                log("NetWorker EXC:", e); traceback.print_exc(); time.sleep(2)

class App(tk.Tk):
    def __init__(self):
        super().__init__()
        self.title("TruckLogger — Temp/Humidity + VOC")
        self.geometry("1180x860")
        self.ui_queue=queue.Queue(); self.worker=None; self.did_auto_download=False
        self.last_file_path=None

        # --- Top bar: status + connection controls ---
        top = ttk.Frame(self); top.pack(side=tk.TOP, fill=tk.X, padx=8, pady=6)
        self.lbl_status = ttk.Label(top, text="Status: idle"); self.lbl_status.pack(side=tk.LEFT, padx=6)
        self.var_auto = tk.BooleanVar(value=True)
        ttk.Checkbutton(top, text="Auto-connect", variable=self.var_auto, command=self.restart_worker).pack(side=tk.LEFT, padx=6)
        ttk.Button(top, text="Connect Now", command=self.manual_connect).pack(side=tk.LEFT, padx=6)

        # --- Dashboard buttons mirrored here ---
        btns = ttk.Frame(self); btns.pack(side=tk.TOP, fill=tk.X, padx=8, pady=2)
        self.btn_download = ttk.Button(btns, text="Download CSV (All)", command=self.download_csv_all, state=tk.DISABLED); self.btn_download.pack(side=tk.LEFT, padx=4)
        ttk.Button(btns, text="Open Portal", command=lambda: webbrowser.open(BASE_URL)).pack(side=tk.LEFT, padx=4)
        ttk.Button(btns, text="Set RTC = My Time", command=self.set_rtc_now).pack(side=tk.LEFT, padx=4)
        ttk.Button(btns, text="Calibrate AIR (1m)", command=self.cal_air).pack(side=tk.LEFT, padx=4)
        ttk.Button(btns, text="Calibrate FRESH (30m)", command=self.cal_fresh).pack(side=tk.LEFT, padx=4)
        ttk.Button(btns, text="Erase Logs", command=self.reset_logs).pack(side=tk.LEFT, padx=4)

        # --- Live section (from /status) ---
        live = ttk.LabelFrame(self, text="Live (from /status)"); live.pack(side=tk.TOP, fill=tk.X, padx=8, pady=6)
        grid = ttk.Frame(live); grid.pack(fill=tk.X, padx=6, pady=6)
        self.var_rtc=tk.StringVar(value="--"); self.var_t=tk.StringVar(value="--"); self.var_h=tk.StringVar(value="--")
        self.var_voc=tk.StringVar(value="--"); self.var_fresh=tk.StringVar(value="--")
        def row(r, label, var): ttk.Label(grid,text=label,width=18).grid(row=r,column=0,sticky="w"); ttk.Label(grid,textvariable=var).grid(row=r,column=1,sticky="w")
        row(0,"RTC (IST):",self.var_rtc); row(1,"Temp (°C):",self.var_t); row(2,"Humidity (%):",self.var_h); row(3,"VOC (mV):",self.var_voc); row(4,"Freshness:",self.var_fresh)

        # --- Plot options (thresholds + local CSV) ---
        src = ttk.LabelFrame(self, text="Plot Options"); src.pack(side=tk.TOP, fill=tk.X, padx=8, pady=6)
        ttk.Label(src, text="Temp threshold (°C):").pack(side=tk.LEFT, padx=4)
        self.var_t_thr = tk.DoubleVar(value=25.0); ttk.Entry(src, width=7, textvariable=self.var_t_thr).pack(side=tk.LEFT)
        ttk.Label(src, text="  RH threshold (%):").pack(side=tk.LEFT, padx=4)
        self.var_h_thr = tk.DoubleVar(value=50.0); ttk.Entry(src, width=7, textvariable=self.var_h_thr).pack(side=tk.LEFT)
        ttk.Button(src, text="Apply thresholds", command=self.replot_thresholds).pack(side=tk.LEFT, padx=8)
        ttk.Button(src, text="Pick CSV...", command=self.pick_csv).pack(side=tk.LEFT, padx=8)

        # --- Summary of over-threshold durations ---
        sm = ttk.LabelFrame(self, text="Over-threshold Duration (from current CSV)"); sm.pack(side=tk.TOP, fill=tk.X, padx=8, pady=4)
        self.var_summary = tk.StringVar(value="--"); ttk.Label(sm, textvariable=self.var_summary).pack(side=tk.LEFT, padx=8)

        # --- Temperature plot ---
        boxT = ttk.LabelFrame(self, text="Temperature (°C)"); boxT.pack(side=tk.TOP, fill=tk.BOTH, expand=True, padx=8, pady=6)
        self.figT = Figure(figsize=(6.4,3.5), dpi=100); self.axT = self.figT.add_subplot(111)
        self.axT.set_xlabel("Sample (1/min)"); self.axT.set_ylabel("Temp °C"); self.axT.grid(True, linestyle="--", alpha=0.3)
        self.canvasT = FigureCanvasTkAgg(self.figT, master=boxT); self.canvasT.get_tk_widget().pack(fill=tk.BOTH, expand=True)

        # --- Humidity plot ---
        boxH = ttk.LabelFrame(self, text="Humidity (%)"); boxH.pack(side=tk.TOP, fill=tk.BOTH, expand=True, padx=8, pady=6)
        self.figH = Figure(figsize=(6.4,3.5), dpi=100); self.axH = self.figH.add_subplot(111)
        self.axH.set_xlabel("Sample (1/min)"); self.axH.set_ylabel("RH %"); self.axH.grid(True, linestyle="--", alpha=0.3)
        self.canvasH = FigureCanvasTkAgg(self.figH, master=boxH); self.canvasH.get_tk_widget().pack(fill=tk.BOTH, expand=True)

        # start background tasks
        self.start_worker()
        self.after(800, self.process_queue)
        self.after(POLL_STATUS_MS, self.tick_status)

    # ----- worker lifecycle -----
    def restart_worker(self): self.stop_worker(); self.start_worker()
    def start_worker(self):
        if getattr(self,"worker",None) and self.worker.is_alive(): return
        self.worker = NetWorker(self.ui_queue, auto_connect=self.var_auto.get()); self.worker.start()
    def stop_worker(self):
        if getattr(self,"worker",None):
            self.worker.stop()
            try: self.worker.join(timeout=1.0)
            except Exception: pass

    # ----- net actions -----
    def manual_connect(self):
        self.lbl_status.config(text="Status: Connecting...")
        if not scan_for_ssid():
            messagebox.showwarning("TruckLogger", f"SSID '{ESP_SSID}' not found nearby."); return
        ok,msg = connect_to_ssid()
        if not ok: messagebox.showerror("TruckLogger", f"Connect failed: {msg}"); return
        self.after(1500, self.tick_status)

    def process_queue(self):
        try:
            while True:
                kind,payload = self.ui_queue.get_nowait()
                if kind=="net":
                    st=payload.get("state"); msg=payload.get("msg","")
                    self.lbl_status.config(text=f"Status: {st} — {msg}")
                    if st=="connected":
                        self.btn_download.config(state=tk.NORMAL)
                        if not self.did_auto_download:
                            self.did_auto_download=True
                            self.auto_download_csv()
                    else:
                        self.btn_download.config(state=tk.DISABLED)
        except queue.Empty:
            pass
        finally:
            self.after(600, self.process_queue)

    # ----- helpers -----
    def _downloads_dir(self):
        base = os.path.join(os.path.expanduser("~"), "Downloads")
        return base if os.path.isdir(base) else os.getcwd()

    def _save_stream(self, resp, outfile):
        tmp=outfile+".part"; total=0; log("Saving to", outfile)
        with open(tmp,"wb") as f:
            for chunk in resp.iter_content(chunk_size=16384):
                if chunk: f.write(chunk); total += len(chunk)
        if os.path.exists(outfile):
            try: os.remove(outfile)
            except Exception: pass
        os.replace(tmp,outfile); log("Saved", outfile, "size", total, "bytes")

    # ----- mirrored dashboard buttons -----
    def auto_download_csv(self):
        folder=self._downloads_dir(); ts=datetime.now().strftime("%Y%m%d_%H%M%S")
        path=os.path.join(folder, f"TruckLogger_log_{ts}.csv")
        def work():
            try:
                r=requests.get(f"{BASE_URL}/download", timeout=(5,90), stream=True, headers={"Connection":"close"})
                if r.ok:
                    self._save_stream(r, path); self.last_file_path=path
                    self.after(0, lambda: self.lbl_status.config(text=f"Status: connected — saved {os.path.basename(path)}"))
                    self.after(0, self.plot_from_file)
                else:
                    log("Auto-download HTTP error:", r.status_code, r.text[:300])
                    self.after(0, lambda: self.lbl_status.config(text=f"HTTP {r.status_code} on /download"))
            except Exception as e:
                log("Auto-download EXC:", e); traceback.print_exc()
                self.after(0, lambda: self.lbl_status.config(text="Auto-download failed — see console"))
        threading.Thread(target=work, daemon=True).start()

    def download_csv_all(self):
        if not have_link_to_esp():
            messagebox.showwarning("TruckLogger","ESP not reachable. Connect to TruckLogger AP."); return
        ts=datetime.now().strftime("%Y%m%d_%H%M%S"); default=f"log_{ts}.csv"
        fname=filedialog.asksaveasfilename(defaultextension=".csv", initialfile=default, filetypes=[("CSV files","*.csv"),("All files","*.*")])
        if not fname: return
        def work():
            try:
                r=requests.get(f"{BASE_URL}/download", timeout=(5,90), stream=True, headers={"Connection":"close"})
                if not r.ok:
                    log("Manual download HTTP error:", r.status_code, r.text[:300])
                    self.after(0, lambda: messagebox.showerror("TruckLogger", f"HTTP {r.status_code}")); return
                self._save_stream(r,fname); self.last_file_path=fname
                self.after(0, lambda: messagebox.showinfo("TruckLogger", f"Saved: {fname}"))
                self.after(0, self.plot_from_file)
            except Exception as e:
                log("Manual download EXC:", e); traceback.print_exc()
                self.after(0, lambda: messagebox.showerror("TruckLogger", str(e)))
        threading.Thread(target=work, daemon=True).start()

    def reset_logs(self):
        if not have_link_to_esp():
            messagebox.showwarning("TruckLogger","ESP not reachable. Connect to TruckLogger AP."); return
        if not messagebox.askyesno("TruckLogger","Erase all logs on device?"): return
        def work():
            try:
                r=requests.get(f"{BASE_URL}/reset", timeout=6)
                if 200 <= r.status_code < 400:
                    self.after(0, lambda: messagebox.showinfo("TruckLogger","Logs erased on device."))
                else:
                    log("Reset HTTP error:", r.status_code, r.text[:300])
                    self.after(0, lambda: messagebox.showerror("TruckLogger", f"Reset failed: HTTP {r.status_code}"))
            except Exception as e:
                log("Reset EXC:", e); traceback.print_exc()
                self.after(0, lambda: messagebox.showerror("TruckLogger", f"Reset failed:\n{e}"))
        threading.Thread(target=work, daemon=True).start()

    def cal_air(self):
        if not have_link_to_esp():
            messagebox.showwarning("TruckLogger","ESP not reachable. Connect to TruckLogger AP."); return
        def work():
            try:
                r=requests.get(f"{BASE_URL}/cal_air", timeout=6)
                if r.ok:
                    self.after(0, lambda: messagebox.showinfo("TruckLogger","AIR calibration started (1 min). Keep device in clean air."))
                else:
                    log("cal_air HTTP error:", r.status_code, r.text[:300])
                    self.after(0, lambda: messagebox.showerror("TruckLogger", f"HTTP {r.status_code}"))
            except Exception as e:
                log("cal_air EXC:", e); traceback.print_exc()
                self.after(0, lambda: messagebox.showerror("TruckLogger", f"Calibration error:\n{e}"))
        threading.Thread(target=work, daemon=True).start()

    def cal_fresh(self):
        if not have_link_to_esp():
            messagebox.showwarning("TruckLogger","ESP not reachable. Connect to TruckLogger AP."); return
        def work():
            try:
                r=requests.get(f"{BASE_URL}/cal_fresh", timeout=6)
                if r.ok:
                    self.after(0, lambda: messagebox.showinfo("TruckLogger","FRESH calibration started (~30 min). Place near fresh food sample."))
                else:
                    log("cal_fresh HTTP error:", r.status_code, r.text[:300])
                    self.after(0, lambda: messagebox.showerror("TruckLogger", f"HTTP {r.status_code}"))
            except Exception as e:
                log("cal_fresh EXC:", e); traceback.print_exc()
                self.after(0, lambda: messagebox.showerror("TruckLogger", f"Calibration error:\n{e}"))
        threading.Thread(target=work, daemon=True).start()

    def set_rtc_now(self):
        if not have_link_to_esp():
            messagebox.showwarning("TruckLogger","ESP not reachable. Connect to TruckLogger AP."); return
        d=datetime.now()
        url=(f"{BASE_URL}/set_rtc?y={d.year}&mo={d.month}&d={d.day}&h={d.hour}&mi={d.minute}&s={d.second}")
        try:
            r=requests.get(url, timeout=6)
            if r.ok:
                messagebox.showinfo("TruckLogger", "RTC set successfully.")
                self.after(1000, self.tick_status)
            else:
                log("set_rtc HTTP error:", r.status_code, r.text[:300])
                messagebox.showerror("TruckLogger", f"RTC set failed: HTTP {r.status_code}")
        except Exception as e:
            log("set_rtc EXC:", e); traceback.print_exc()
            messagebox.showerror("TruckLogger", f"RTC set failed:\n{e}")

    # ----- polling status -----
    def tick_status(self):
        def work():
            try:
                r=requests.get(f"{BASE_URL}/status", timeout=4)
                if r.ok:
                    j=r.json()
                    self.var_rtc.set(j.get("rtc","--"))
                    self.var_t.set(j.get("temp","--"))
                    self.var_h.set(j.get("rh","--"))
                    self.var_voc.set(j.get("voc","--"))
                    self.var_fresh.set(j.get("fresh","--"))
                else:
                    log("Status HTTP error:", r.status_code, r.text[:200])
            except Exception as e:
                log("Status EXC:", e); traceback.print_exc()
        threading.Thread(target=work, daemon=True).start()
        self.after(POLL_STATUS_MS, self.tick_status)

    # ----- local CSV handling / plotting -----
    def pick_csv(self):
        fname = filedialog.askopenfilename(title="Choose CSV", filetypes=[("CSV files","*.csv"),("All files","*.*")])
        if not fname: return
        self.last_file_path=fname; self.plot_from_file()

    def _parse_csv(self, path):
        temps=[]; hums=[]; fresh=[]; times=[]
        try:
            with open(path, "r", encoding="utf-8", errors="ignore") as f:
                header=f.readline()
                for line in f:
                    line=line.strip()
                    if not line: continue
                    parts=[p.strip() for p in line.split(",")]
                    if len(parts)<5: continue
                    times.append(parts[0])
                    try: temps.append(float(parts[1]))
                    except: temps.append(float('nan'))
                    try: hums.append(float(parts[2]))
                    except: hums.append(float('nan'))
                    fresh.append(parts[3].lower())
        except Exception as e:
            log("CSV parse EXC:", e); traceback.print_exc()
        return times, temps, hums, fresh

    def _shade_freshness(self, ax, fresh):
        if not fresh: return
        n=len(fresh); i=0
        while i<n:
            label=fresh[i].strip().lower()
            if "likely" in label and "spoil" in label: key="likely spoiled"
            elif "spoil" in label and "likely" not in label: key="spoiling"
            elif "fresh" in label: key="fresh"
            else: key=""
            j=i+1
            while j<n:
                nxt=fresh[j].strip().lower()
                if "likely" in nxt and "spoil" in nxt: nxtkey="likely spoiled"
                elif "spoil" in nxt and "likely" not in nxt: nxtkey="spoiling"
                elif "fresh" in nxt: nxtkey="fresh"
                else: nxtkey=""
                if nxtkey!=key: break
                j+=1
            if key in SHADE:
                color, alpha = SHADE[key]
                ax.axvspan(i-0.5, j-0.5, color=color, alpha=alpha, lw=0, zorder=0.2)
            i=j

    def plot_from_file(self):
        path=self.last_file_path
        if not path or not os.path.exists(path):
            log("No CSV to plot."); return
        times, temps, hums, fresh = self._parse_csv(path)
        xs=list(range(len(temps)))

        # Temperature
        self.axT.clear(); self.axT.grid(True, linestyle="--", alpha=0.3, zorder=0.1)
        self._shade_freshness(self.axT, fresh)
        self.axT.set_xlabel("Sample (1/min)"); self.axT.set_ylabel("Temp °C")
        self.axT.plot(xs, temps, label="Temp °C", zorder=1.0)
        try: self.axT.axhline(float(self.var_t_thr.get()), linestyle="--", zorder=1.1)
        except Exception: pass
        self.axT.legend(loc="best"); self.canvasT.draw_idle()

        # Humidity
        self.axH.clear(); self.axH.grid(True, linestyle="--", alpha=0.3, zorder=0.1)
        self._shade_freshness(self.axH, fresh)
        self.axH.set_xlabel("Sample (1/min)"); self.axH.set_ylabel("RH %")
        self.axH.plot(xs, hums, label="RH %", zorder=1.0)
        try: self.axH.axhline(float(self.var_h_thr.get()), linestyle="--", zorder=1.1)
        except Exception: pass
        self.axH.legend(loc="best"); self.canvasH.draw_idle()

        # Over-threshold durations (minutes ≈ samples)
        def minutes_str(m):
            h=int(m//60); mm=int(m%60)
            return f"{h}h {mm}m" if h else f"{mm}m"
        try: t_thr=float(self.var_t_thr.get())
        except Exception: t_thr=25.0
        try: h_thr=float(self.var_h_thr.get())
        except Exception: h_thr=50.0

        t_ex = sum(1 for v in temps if (isinstance(v,(int,float)) and v==v and v>t_thr))
        h_ex = sum(1 for v in hums  if (isinstance(v,(int,float)) and v==v and v>h_thr))
        self.var_summary.set(f"Temp>{t_thr}°C for {minutes_str(t_ex)}  |  RH>{h_thr}% for {minutes_str(h_ex)}")
        self.lbl_status.config(text=f"Plotted {os.path.basename(path)}")

    def replot_thresholds(self):
        if self.last_file_path and os.path.exists(self.last_file_path):
            self.plot_from_file()

    # ----- clean shutdown -----
    def on_close(self):
        try:
            if getattr(self,"worker",None):
                self.worker.stop(); self.worker.join(timeout=1.0)
        except Exception:
            pass
        self.destroy()

def main():
    log("Starting TruckLogger Client v2.4")
    app=App(); app.protocol("WM_DELETE_WINDOW", app.on_close); app.mainloop()

if __name__ == "__main__":
    main()
