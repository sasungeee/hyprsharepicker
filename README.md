# hyprsharepicker

Пикер источников для xdg-desktop-portal-hyprland на C++ и Hyprtoolkit.
Показывает живые превью окон, мониторов и рабочих столов. Область можно
выделить мышью через `slurp`. Шрифты, цвета и скругления берутся из общей
темы Hyprtoolkit (`$XDG_CONFIG_HOME/hypr/hyprtoolkit.conf` или
`~/.config/hypr/hyprtoolkit.conf`).

Для живых превью всех трёх типов нужны Hyprland 0.57+ и
xdg-desktop-portal-hyprland 1.5+. Пикер запрашивает до 30 кадров в секунду
для видимых карточек. Неактивные рабочие столы можно просматривать
без переключения на них. Если приложение приостанавливает отрисовку
в фоне, его содержимое обновится, когда оно отправит новый кадр.
В превью открытого рабочего стола или монитора может быть видно окно пикера.

## Готовый AppImage

Скачайте `hyprsharepicker-linux-x86_64.AppImage` из
[последнего релиза](https://github.com/sasungeee/hyprsharepicker/releases/latest),
сделайте файл исполняемым и положите его в постоянное место:

```sh
chmod +x hyprsharepicker-linux-x86_64.AppImage
mkdir -p "$HOME/.local/bin"
mv hyprsharepicker-linux-x86_64.AppImage "$HOME/.local/bin/hyprsharepicker"
```

AppImage содержит Hyprtoolkit и связанные библиотеки Hyprland. Благодаря
этому обновление этих системных библиотек не требует пересборки пикера.
Сборка предназначена для Linux x86_64 с современной glibc и использует
системный графический драйвер.

## Сборка из исходников

Нужны компилятор C++23, CMake, pkg-config, Hyprtoolkit 0.7+, Hyprutils,
Wayland с `wayland-scanner`, wayland-protocols 1.40+, Cairo и libxkbcommon.
Установите `slurp`, если хотите выделять область.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$HOME/.local"
cmake --build build --parallel
cmake --install build
```

Чтобы самостоятельно собрать AppImage, установите `linuxdeploy` и его
AppImage-плагин, затем выполните:

```sh
packaging/make-appimage.sh
```

Готовый файл и его SHA-256 checksum появятся в каталоге `dist/`.

## Подключение к порталу

В `~/.config/hypr/xdph.conf` добавьте `custom_picker_binary` в блок
`screencopy` или создайте блок, если его ещё нет. Укажите абсолютный путь
к установленному файлу.

```ini
screencopy {
    custom_picker_binary = /home/your-user/.local/bin/hyprsharepicker
}
```

```sh
systemctl --user restart xdg-desktop-portal-hyprland
```

Откройте демонстрацию экрана из приложения. Пикер начнёт со вкладки
**Monitors**. Прокручивайте список колёсиком или полосой прокрутки.
Рабочие столы с номерами идут по возрастанию.
Нажмите на карточку, затем на **Share**. С клавиатуры используйте **Tab**
и **Shift+Tab** для вкладок, стрелки для карточек, **Enter** для подтверждения
и **Esc** для отмены.
Вкладка **Region** открывает выделение, после которого можно проверить
выбор или выделить область заново.

При прямом запуске `./build/hyprsharepicker` доступны превью мониторов и
рабочих столов для проверки интерфейса. Для выбора окна и запуска
трансляции откройте пикер через портал.

Протоколы Hyprland и wlroots в `protocols/` взяты из
[hyprland-protocols](https://github.com/hyprwm/hyprland-protocols) и
[wlr-protocols](https://github.com/swaywm/wlr-protocols).
