"""Interactive, local sign-in for the Waveshare Sleep Number remote."""
import asyncio
import queue
import threading
import tkinter as tk
from tkinter import ttk, messagebox

from bed_remote import BedError, CONFIG, CloudBed, save_config


async def discover(credentials):
    client = CloudBed(credentials)
    try:
        async with asyncio.timeout(30):
            beds = await client.connect()
            return [(b["bedId"], str(b.get("name") or "Smart bed"), str(b.get("model") or ""))
                    for b in beds]
    finally:
        await client.close()


def main():
    root = tk.Tk()
    root.title("Sleep Number  |  Waveshare Remote Deck")
    root.resizable(False, False)
    box = ttk.Frame(root, padding=24)
    box.pack()
    ttk.Label(box, text="Connect your bed", font=("Segoe UI", 18, "bold")).pack(anchor="w")
    ttk.Label(box, text="Sign in with your Sleep Number app account. This community\n"
              "remote uses SleepIQ. Setup does not adjust either side.",
              font=("Segoe UI", 10)).pack(anchor="w", pady=(6, 14))
    ttk.Label(box, text="Email").pack(anchor="w")
    email = ttk.Entry(box, width=48, font=("Segoe UI", 11))
    email.pack(fill="x", pady=(4, 10))
    ttk.Label(box, text="Password").pack(anchor="w")
    password = ttk.Entry(box, show="•", width=48, font=("Segoe UI", 11))
    password.pack(fill="x", pady=(4, 12))
    chosen = ttk.Combobox(box, state="disabled", font=("Segoe UI", 10))
    chosen.pack(fill="x")
    status = tk.StringVar(value="Find your bed, then choose which one to connect.")
    ttk.Label(box, textvariable=status, wraplength=385, justify="left").pack(anchor="w", pady=10)
    actions = ttk.Frame(box)
    actions.pack(fill="x")
    results = queue.SimpleQueue()
    beds = []
    credentials = {}

    def forget():
        if messagebox.askyesno("Disconnect bed", "Remove this PC's saved Sleep Number sign-in?"):
            CONFIG.unlink(missing_ok=True)
            root.destroy()

    def select():
        index = chosen.current()
        if index < 0:
            status.set("Select a bed first.")
            return
        try:
            save_config({**credentials, "bed": beds[index][0]})
        except Exception:
            status.set("Could not save to this Windows account. Try again.")
            return
        credentials.clear()
        messagebox.showinfo("Bed connected", "Open BED on Remote Deck and tap Refresh. "
                            "Check the two numbers against your app before adjusting.")
        root.destroy()

    def receive():
        if results.empty():
            root.after(100, receive)
            return
        rows, error = results.get()
        if error:
            credentials.clear()
            status.set(error)
            email.configure(state="normal")
            password.configure(state="normal")
            password.focus_set()
            button.configure(state="normal")
            return
        beds.extend(rows)
        chosen.configure(state="readonly", values=[
            f"{i+1}. {name}   {model}" for i, (_, name, model) in enumerate(beds)])
        if len(beds) == 1:
            chosen.current(0)
        status.set("Check the bed name. Connect saves your sign-in encrypted for this Windows user.")
        button.configure(text="Connect bed", state="normal", command=select)
        ttk.Button(actions, text="Start over", command=restart).pack(side="left", padx=6)

    def restart():
        root.destroy()
        main()

    def load():
        try:
            results.put((asyncio.run(discover(credentials)), ""))
        except BedError as exc:
            results.put(([], {"dual": "No dual-side bed found on this account.",
                              "login": "SleepIQ did not accept this sign-in. Check your app login."}
                         .get(str(exc), "SleepIQ unavailable. Check the connection and retry.")))
        except Exception:
            results.put(([], "Could not reach SleepIQ. Check your connection and retry."))

    def find():
        if not email.get().strip() or not password.get():
            status.set("Enter the email and password from your Sleep Number account.")
            return
        credentials.update(email=email.get().strip(), password=password.get())
        password.delete(0, "end")
        for item in (button, email, password):
            item.configure(state="disabled")
        status.set("Looking up your beds…")
        threading.Thread(target=load, daemon=True).start()
        receive()

    button = ttk.Button(actions, text="Find beds", command=find)
    button.pack(side="left")
    if CONFIG.exists():
        ttk.Button(actions, text="Disconnect", command=forget).pack(side="right")
    ttk.Button(actions, text="Cancel", command=root.destroy).pack(side="right", padx=6)
    ttk.Label(box, text="Credentials stay on this PC and are sent to Sleep Number for sign-in.",
              font=("Segoe UI", 9), wraplength=388).pack(anchor="w", pady=(14, 0))
    root.update_idletasks()
    root.geometry(f"+{max(0, (root.winfo_screenwidth() - root.winfo_width()) // 2)}"
                  f"+{max(0, (root.winfo_screenheight() - root.winfo_height()) // 2)}")
    root.lift()
    email.focus_set()
    root.mainloop()


if __name__ == "__main__":
    main()
