# PrintIS_test

PrintIS принимает PDF от зарегистрированных компьютеров, проверяет суточный и недельный лимиты и печатает через локальную очередь CUPS. История и расход хранятся в SQLite. Клиент собирается для Windows и Ubuntu.

- [Развёртывание](docs/deployment.md)
- [Руководство администратора](docs/admin.md)
- [Руководство пользователя](docs/user.md)
- [Техническое задание](print-service-spec.md)
- [План разработки](DEVELOPMENT_PLAN.md)

В CMake есть три цели. `printis-server` и `printis-admin` предназначены для Linux. `printis-client` можно собирать отдельно.

## Проверка на Ubuntu

Установите пакеты по инструкции по развёртыванию. Команды сборки и проверки выполняются из корня проекта. [Инструкция по развёртыванию](docs/deployment.md)

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
python3 tests/smoke.py build
```

Сценарий проверки запускает сервер и создаёт временную базу в режиме имитации. Для проверки интерфейса и реальной печати используйте [сценарии развёртывания](docs/deployment.md).
