# xreal-ilook

[![GitHub Sponsors](https://img.shields.io/badge/GitHub%20Sponsors-%D0%BE%D1%82%20%245-EA4AAA?labelColor=24292f&logo=githubsponsors&logoColor=white)](https://github.com/sponsors/davnozdu) [![PayPal](https://img.shields.io/badge/PayPal-%D0%BF%D0%BE%D0%B4%D0%B4%D0%B5%D1%80%D0%B6%D0%B0%D1%82%D1%8C%20%D0%BF%D1%80%D0%BE%D0%B5%D0%BA%D1%82-00457C?labelColor=0070ba&logo=paypal&logoColor=white)](https://paypal.me/davnozdu) [![ЮMoney](https://davnozdu.github.io/support/badges/yoomoney.svg)](https://yoomoney.ru/to/41001241988579)

Клиент видеопортала iLook для очков **XREAL One Pro**: отдельный пункт **iLook** в меню лаунчера.
Фильмы, сериалы, мультфильмы, жанры, годы и поиск; выбор озвучки, продолжение с места остановки,
переход к следующей серии.

Нужна своя подписка: ссылку на портал выдаёт провайдер. В программе и в этом репозитории ссылок нет.

## Ссылка на портал

Файл `ilook.txt` в корне памяти очков (`/media_data/ilook.txt`):

```
PORTAL=portal::[key:ВАШ_КЛЮЧ]http://адрес/api/v1/
QUALITY=1080
```

Изменить его можно двумя способами:

- **Текстовым файлом.** Подключите очки к компьютеру или откройте файлы очков через WEB-портал. Файл
  появляется после установки. Подойдёт и файл, где есть только сама ссылка.
- **Через WEB-портал очков:** вкладка «Очки», раздел iLook (нужен
  [xreal-portal](https://github.com/davnozdu/xreal-portal) с этим разделом).

Перезагрузка не нужна: ссылка читается при открытии iLook. Если с ней что-то не так, приложение пишет, что
именно: файл пуст, ссылка не распознана, портал не принял ключ или не отвечает.

`QUALITY` - наибольшее качество: 1080, 720 или 480. Пока на очки идёт картинка по DisplayPort,
видеопамяти меньше, и берётся 720 (`DP_QUALITY`).

## Управление

`+` / `−` - выбор, `ALT` или центральная кнопка - открыть, двойной `ALT` - назад, удержание `ALT` 2 секунды -
выход.

## Как устроено

| Часть | Что делает |
|---|---|
| `server/` | сервер на `127.0.0.1:8140`: говорит с порталом, хранит места просмотра, отдаёт видео плееру |
| `client/` | экран: клиент [xreal-plex](https://github.com/davnozdu/xreal-plex) с режимом `--ilook` |
| плеер | штатный `xreal_miniplay`, аппаратный H.264 |

- Ключ входит в адреса видео, поэтому плеер получает плейлист с локальными адресами, а сервер качает сегменты
  сам: по одному, с запасом до 40 МБ в памяти. После обрыва связи он продолжает с того же байта. Ключ не
  попадает ни в журналы, ни в файлы состояния.
- Берётся лучшее качество, которое очки умеют показать: H.264 или HEVC 8 бит до 1080p. Фильмы, которые есть
  только в 4K HDR, не открываются, приложение об этом говорит.
- Места просмотра и выбранная озвучка лежат в `/usrdata/ilook/cache`.

## Установка

Архив `xreal-ilook.tar.gz` из [релиза](https://github.com/davnozdu/xreal-ilook/releases) сделан в формате
[xreal-installer](https://github.com/davnozdu/xreal-installer). Нужны пакеты `launcher` и `player`.

Из собранных файлов: положите `dist/ilook`, `dist/xreal_plex` и содержимое `device/` в один каталог на очках и
запустите там `sh install.sh`.

## Сборка

```
git clone --recursive https://github.com/davnozdu/xreal-ilook
cd xreal-ilook
./build.py                                          # для очков, нужен только zig
./build.py --asan && python3 tests/test_server.py   # проверка на поддельном портале
tools/snap.sh /tmp/shots                            # снимки экранов, нужен запущенный dist/ilook-host
```

`ILOOK_PROXY=хост:порт` в окружении сервера направляет http-запросы через прокси: так проверяются очки без
интернета.
