# Развёртывание PrintIS

## Сборка на Ubuntu 26.04

```bash
sudo apt update
sudo apt install build-essential cmake qt6-base-dev qt6-websockets-dev \
  qt6-httpserver-dev qt6-pdf-dev libqt6sql6-sqlite cups cups-client cups-ipp-utils \
  libcups2-dev usbutils openssl curl python3

cd ~/projects/PrintIS_test
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
```

Для установки только сервера и админ-утилиты на Linux укажите `-DPRINTIS_BUILD_CLIENT=OFF` при конфигурации CMake. В Ubuntu пакет разработки Qt HTTP Server требует CMake-конфигурацию WebSockets из `qt6-websockets-dev`.

## Локальная проверка на Ubuntu

Для пробного запуска используйте отдельный каталог данных. Откройте терминал, задайте пробные лимиты и запустите службу в режиме имитации.

```bash
build/printis-admin --data-dir data/demo init
build/printis-admin --data-dir data/demo limits --daily 20 --weekly 100
build/printis-admin --data-dir data/demo register 127.0.0.1 --alias 'Ubuntu'
build/printis-server --data-dir data/demo --simulate
```

Во втором терминале запустите `build/printis-client` и подключитесь к `http://127.0.0.1:8443`. По умолчанию сервер слушает только `127.0.0.1`. При имитации задания проходят те же проверки, а расход в тестовой базе учитывается расчётно.

Для реальной печати подключите принтер, определите его модель через `lsusb` и найдите соответствующую очередь через `lpstat -v`. В командах используется очередь `MFC-7840W`. Подставьте имя очереди подключённого принтера.

```bash
lpoptions -p MFC-7840W -l
lp -d MFC-7840W -o job-sheets=none /путь/к/тесту.pdf
```

Убедитесь, что лист вышел и настройки диапазона и копий работают. Проверьте дуплекс на модели, где он поддерживается. Затем повторите настройку с каталогом `data/home` и вместо `--simulate` передайте `--printer MFC-7840W`. Используйте `--trust-cups-sheets` после проверки, что `job-media-sheets-completed` для выбранной очереди соответствует физическим листам при успешной и прерванной печати. По умолчанию расход начатого задания учитывается расчётно.

Реальный сервер по умолчанию показывает **Отправлено на печать** после передачи в принтер. Параметр `--watch-output-seconds` задаёт длительность дальнейшего опроса задания. По умолчанию это 60 секунд, допустимы значения от 0 до 600. Общие предупреждения очереди отображаются независимо от этого интервала.

Включайте `--confirm-cups-output` вместе с `--trust-cups-sheets` только на очереди, где проверено, что CUPS сообщает успешное завершение и точное число листов по ID после физического выхода последнего листа. Для проверки проследите за одностраничной печатью с холодного принтера и за заданием при пустом лотке. Для текущей USB-очереди Brother оставьте настройки подтверждения по умолчанию.

## Домашняя проверка на Windows с сервером в ВМ

1. Скопируйте исходники проекта и тестовый PDF в место, доступное из Windows. Загрузите Windows на том же ПК. Создайте ВМ с Ubuntu Server 26.04 в VirtualBox. Добавьте сетевой адаптер Host-Only для связи Windows с ВМ и NAT для доступа гостевой Ubuntu к репозиториям. Сохраните стабильные IP Windows и Ubuntu в Host-Only-сети. Ниже используются примеры `192.168.56.1` для Windows и `192.168.56.10` для ВМ. [Сетевые режимы VirtualBox](https://docs.oracle.com/en/virtualization/virtualbox/7.2/user/networkingdetails.html)
2. Передайте принтер в ВМ через меню **Devices → USB**. Проверьте устройство командой `lsusb` внутри гостевой Ubuntu. Установите драйвер выбранного принтера, настройте локальную очередь CUPS и вручную распечатайте тестовый PDF через `lp`. [USB в VirtualBox](https://docs.oracle.com/en/virtualization/virtualbox/7.2/user/working-with-vms.html)
3. Соберите сервер внутри ВМ с `-DPRINTIS_BUILD_CLIENT=OFF`. Подготовьте TLS по инструкции ниже, зарегистрируйте IP Windows, запустите сервер и проверьте из PowerShell командой `curl.exe https://192.168.56.10:8443/api/v1/health`. Ответ должен содержать `"status":"ok"`.
4. На Windows соберите и установите клиент. Подключитесь к `https://192.168.56.10:8443`, отправьте PDF и сверьте физический результат с настройками и историей в админ-утилите. В этой проверке Windows выступает клиентом, а CUPS получает PDF через сервер в ВМ.

### Сертификат для домашней проверки

Для рабочего развёртывания используйте сертификат от доверенного в вашей сети центра сертификации. Для домашнего теста можно создать отдельный локальный CA. Сгенерируйте ключи и сертификаты в гостевой Ubuntu с её фактическим IP.

```bash
umask 077
mkdir -p ~/printis-tls
cd ~/printis-tls
SERVER_IP=192.168.56.10

openssl req -x509 -newkey rsa:3072 -nodes -days 90 \
  -keyout ca.key -out ca.pem -subj '/CN=PrintIS Home CA' \
  -addext 'basicConstraints=critical,CA:TRUE,pathlen:0' \
  -addext 'keyUsage=critical,keyCertSign,cRLSign'

openssl req -new -newkey rsa:2048 -nodes \
  -keyout server.key -out server.csr -subj "/CN=$SERVER_IP"
printf '%s\n' "subjectAltName=IP:$SERVER_IP" 'extendedKeyUsage=serverAuth' \
  'basicConstraints=critical,CA:FALSE' 'keyUsage=critical,digitalSignature,keyEncipherment' > server.ext
openssl x509 -req -in server.csr -CA ca.pem -CAkey ca.key -CAcreateserial \
  -out server.pem -days 30 -sha256 -extfile server.ext
openssl x509 -in ca.pem -outform DER -out PrintIS-Home-CA.cer
```

Перенесите на Windows только публичный `PrintIS-Home-CA.cer` и импортируйте его в доверенные корневые центры текущего пользователя командой PowerShell.

```powershell
certutil -user -addstore Root .\PrintIS-Home-CA.cer
```

Вернитесь в каталог проекта на Linux. Для регистрации подставьте IP Windows, а для запуска сервера используйте IP ВМ и имя очереди CUPS.

```bash
cd ~/projects/PrintIS_test
build/printis-admin --data-dir data/vm init
build/printis-admin --data-dir data/vm limits --daily 20 --weekly 100
build/printis-admin --data-dir data/vm register 192.168.56.1 --alias 'Windows'
build/printis-server --data-dir data/vm --listen 192.168.56.10 --port 8443 \
  --printer MFC-7840W --cert "$HOME/printis-tls/server.pem" --key "$HOME/printis-tls/server.key"
```

### Установка клиента на Windows

1. Установите Visual Studio Build Tools 2022 с рабочей нагрузкой **Desktop development with C++**, MSVC x64 и Windows SDK. В Qt Online Installer установите Qt 6.10.x для **MSVC 2022 64-bit**, включая **Qt PDF**. Установите CMake через Visual Studio Installer, если его нет. [Установка компилятора MSVC](https://learn.microsoft.com/en-us/cpp/overview/acquire-msvc) · [Установка Qt](https://doc.qt.io/qt-6/qt-online-installation.html)
2. В **x64 Native Tools Command Prompt for VS 2022** перейдите в каталог проекта. Задайте `QT_DIR` для установленного комплекта Qt.

   ```bat
   set "QT_DIR=C:\Qt\6.10.2\msvc2022_64"
   cmake -S . -B build-win -G "Visual Studio 17 2022" -A x64 -DPRINTIS_BUILD_SERVER=OFF "-DCMAKE_PREFIX_PATH=%QT_DIR%"
   cmake --build build-win --config Release --target printis-client
   mkdir "%LOCALAPPDATA%\PrintIS"
   copy /Y build-win\Release\printis-client.exe "%LOCALAPPDATA%\PrintIS\"
   "%QT_DIR%\bin\windeployqt.exe" --release "%LOCALAPPDATA%\PrintIS\printis-client.exe"
   ```

3. Запустите `%LOCALAPPDATA%\PrintIS\printis-client.exe`. При переносе выпускного каталога на другой ПК сохраняйте DLL и подкаталоги, созданные `windeployqt`. Для ПК без среды разработки используйте официальный Microsoft Visual C++ Redistributable x64. [Развёртывание Qt на Windows](https://doc.qt.io/qt-6.10/windows-deployment.html)

## Постоянный запуск на Linux через systemd

Пример предполагает, что CUPS уже настроен на сервере, TLS-файлы получены, а доступ к API ограничен клиентской подсетью сетевым экраном. TLS-сертификат должен содержать DNS-имя или IP, которое указывают клиенты. CUPS оставьте на локальном сокете. Следующие команды выполняются из каталога проекта. Подставьте имена файлов сертификата и ключа.

```bash
getent passwd printis >/dev/null || sudo useradd --system --user-group --no-create-home --shell /usr/sbin/nologin printis
sudo cmake --install build --prefix /usr/local
sudo install -d -m 0750 -o root -g printis /etc/printis
sudo install -d -m 0700 -o printis -g printis /var/lib/printis
sudo install -m 0640 -o root -g printis ./server.pem ./server.key /etc/printis/
sudo install -m 0644 deploy/printis.service /etc/systemd/system/
sudoedit /etc/printis/server.env
```

В `/etc/printis/server.env` задайте IP сервера и имя локальной очереди CUPS.

```ini
PRINTIS_LISTEN=192.168.56.10
PRINTIS_PRINTER=MFC-7840W
```

Проверьте доступ сервисного пользователя к очереди, создайте базу и задайте лимиты. Зарегистрируйте IP клиентов согласно [руководству администратора](admin.md).

```bash
sudo -u printis lpstat -p MFC-7840W
sudo -u printis printis-admin --data-dir /var/lib/printis init
sudo -u printis printis-admin --data-dir /var/lib/printis limits --daily 20 --weekly 100
sudo systemctl daemon-reload
sudo systemctl enable --now printis
sudo systemctl status printis
sudo journalctl -u printis -n 50
```

Для сохранения истории и восстановления после перезапуска сохраняйте каталог данных SQLite и активные PDF. Создавайте согласованную резервную копию всего каталога после остановки сервиса. В CUPS сохраняйте историю заданий, чтобы PrintIS мог подтвердить итог после перезапуска. Для рабочей сети закрепите IP клиентов и проверьте приёмку на нескольких ПК после успешной домашней печати.

Qt HTTP Server здесь обслуживает доверенную локальную сеть. Приложение проверяет размер PDF до записи на диск. Qt 6.10 буферизует тело HTTP-запроса до маршрутизации, поэтому при эксплуатации используйте ограничение доступа к порту API на уровне сети. [Настройки Qt HTTP Server](https://doc.qt.io/qt-6.10/qhttpserverconfiguration.html)
