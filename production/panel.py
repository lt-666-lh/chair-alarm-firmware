import sys
import threading
import tkinter as tk
from tkinter import messagebox, simpledialog, ttk
from serial.tools.list_ports import comports
import station

if sys.stdout is None:
    import os
    sys.stdout = sys.stderr = open(os.devnull, 'w')


def main():
    root = tk.Tk()
    root.title('起坐报警器  ·  生产配置')
    root.geometry('640x575')
    root.minsize(620, 560)
    root.option_add('*Font', '{Microsoft YaHei UI} 10')
    box = ttk.Frame(root, padding=22)
    box.pack(fill='both', expand=True)
    box.columnconfigure(1, weight=1)
    ttk.Label(box, text='设备身份与固件', font=('Microsoft YaHei UI',17,'bold')).grid(row=0,columnspan=3,sticky='w')
    ttk.Label(box, text='ESP32-C3  /  4 MB     ·     按住 SW3，点按 SW2，再松开 SW3 进入下载模式').grid(row=1,columnspan=3,sticky='w',pady=(4,15))
    port = ttk.Combobox(box,state='readonly')
    number = ttk.Entry(box)
    secret = ttk.Entry(box,show='●')
    def refresh():
        ports = [p.device for p in comports() if p.vid is not None]
        port['values'] = ports
        port.set('COM19' if 'COM19' in ports else ports[0] if len(ports)==1 else '')
    refresh()
    refresh_btn = ttk.Button(box,text='刷新',command=refresh)
    refresh_btn.grid(row=2,column=2,padx=(8,0))
    for row, (label, widget) in enumerate([('下载串口',port),('设备编号',number),('签名密钥',secret)],2):
        ttk.Label(box,text=label).grid(row=row,column=0,sticky='w',padx=(0,15))
        widget.grid(row=row,column=1,sticky='ew',pady=6,ipady=3)
    ttk.Label(box,text='编号保留前导零。密钥只用于本次写入，板上只读分区未加密。',foreground='#88430a').grid(row=5,columnspan=3,sticky='w',pady=6)
    bar = ttk.Frame(box)
    bar.grid(row=6,columnspan=3,sticky='ew',pady=9)
    output=tk.Text(box,height=10,bg='#13283b',fg='#e2f4fc',relief='flat',padx=10,pady=8,state='disabled')
    box.rowconfigure(7,weight=1)
    output.grid(row=7,columnspan=3,sticky='nsew')
    state=tk.StringVar(value='新板及旧版迁移请选择「一键烧录并配置」')
    ttk.Label(box,textvariable=state).grid(row=8,columnspan=3,sticky='w',pady=(9,0))
    busy=False
    def append(msg):
        print(msg, flush=True)
        output.configure(state='normal')
        output.insert('end',msg+'\n')
        output.see('end')
        output.configure(state='disabled')
    def ask(mac,old,new,note):
        def show():
            msg=f'主板 {mac}\n目标编号 {new}\n{note}'
            if '覆盖已有身份' in note:
                return simpledialog.askstring('确认覆盖身份',msg+f'\n请输入原编号 {old} 确认覆盖',parent=root)==old
            return messagebox.askokcancel('核对设备',msg,parent=root)
        done=threading.Event()
        result=[]
        def prompt():
            try:
                result.append(show())
            finally:
                done.set()
        root.after(0,prompt)
        done.wait()
        return bool(result and result[0])
    def toggle(active):
        nonlocal busy
        busy=active
        for w in [*bar.winfo_children(),refresh_btn,number,secret]:
            w.configure(state='disabled' if active else 'normal')
        port.configure(state='disabled' if active else 'readonly')
        state.set('操作中，请保持供电与接线' if active else '操作结束，请查看上方记录')
    def start(action):
        device, num = port.get(), number.get()
        if not device:
            return messagebox.showinfo('下载串口','请先选择 ESP-Prog 串口')
        key=''
        if action in ('写入身份','一键烧录并配置'):
            key=secret.get()
            try:
                station.identity(num,key)
            except station.StationError as e:
                return messagebox.showerror('检查输入',str(e))
            secret.delete(0,'end')
        toggle(True)
        append(f'正在连接 {device}  ·  {action}')
        def work():
            def log(msg):
                root.after(0,append,msg)
            try:
                station.run(device,action,num,key,ask,log)
            except station.StationError as e:
                log(str(e))
            except Exception as e:
                log('操作失败，未确认完成。错误类型 '+type(e).__name__)
            finally:
                root.after(0,toggle,False)
        threading.Thread(target=work).start()
    for name in ['读取编号','写入身份','烧录固件','一键烧录并配置']:
        ttk.Button(bar,text=name,command=lambda n=name:start(n)).pack(side='left',expand=True,fill='x',padx=2,ipady=4)
    root.protocol('WM_DELETE_WINDOW',lambda: None if busy else root.destroy())
    root.mainloop()


if __name__=='__main__':
    if sys.argv[1:] == ['--self-test']:
        station.images()
        assert station.read_number(station.identity('001','sample')) == '001'
    else:
        main()

