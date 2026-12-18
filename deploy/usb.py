#!/usr/bin/python3
"""Select a driver only when an unambiguous exact model is installed."""
import re
import subprocess
from urllib.parse import unquote


def lines(*args):
    return subprocess.check_output(args, timeout=30, text=True, env={"LC_ALL": "C.UTF-8", "PATH": "/usr/sbin:/usr/bin"}).splitlines()


def normalized(value):
    return re.sub("[^a-z0-9]", "", value.lower())


def setup():
    existing = lines("lpstat", "-v")
    usb = [line.split()[1] for line in lines("lpinfo", "-v") if line.startswith("direct usb://")]
    if len(usb) != 1:
        print("Для автоматической настройки нужно одно USB-устройство. Выберите очередь в мастере.")
        return
    uri = usb[0]
    if any(uri in item or "PrintIS_USB:" in item for item in existing):
        print("Очередь уже существует. Выберите её при настройке.")
        return
    model = normalized(unquote(uri[6:].split("?")[0]))
    for line in lines("lpinfo", "-m"):
        driver, _, description = line.partition(" ")
        if model and normalized(description.split(",")[0]) == model:
            subprocess.run(["lpadmin", "-p", "PrintIS_USB", "-v", uri, "-m", driver, "-E", "-o", "printer-is-shared=false"], timeout=30, check=True)
            print("Создана очередь PrintIS_USB.")
            return
    print("Точный драйвер не найден. Добавьте очередь в CUPS и выполните sudo pis setup.")


if __name__ == "__main__":
    try:
        setup()
    except (OSError, subprocess.SubprocessError) as exc:
        print("Не удалось проверить CUPS или USB.", exc)
