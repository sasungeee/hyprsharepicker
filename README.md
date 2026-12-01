# hyprsharepicker

Пикер источников для xdg-desktop-portal-hyprland на C++ и Hyprtoolkit.
Показывает живые превью окон, мониторов и рабочих столов. Область можно
выделить мышью через `slurp`. Шрифты, цвета и скругления берутся из общей
темы Hyprtoolkit (`$XDG_CONFIG_HOME/hypr/hyprtoolkit.conf` или
`~/.config/hypr/hyprtoolkit.conf`).

Для живых превью всех трёх типов нужны Hyprland 0.57+ и
xdg-desktop-portal-hyprland 1.5+. На открытой странице пикер запрашивает
до пяти кадров в секунду. Неактивные рабочие столы можно просматривать
без переключения на них. Если приложение приостанавливает отрисовку
в фоне, его содержимое обновится, когда оно отправит новый кадр.
В превью открытого рабочего стола или монитора может быть видно окно пикера.

## Сборка и подключение

Нужны компилятор C++23, CMake, pkg-config, Hyprtoolkit 0.7+, Hyprutils,
Wayland с `wayland-scanner`, wayland-protocols 1.40+, Cairo и libxkbcommon.
Установите `slurp`, если хотите выделять область.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$HOME/.local"
cmake --build build --parallel
cmake --install build
```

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

Откройте демонстрацию экрана из приложения. Нажмите на карточку, затем
на **Share**. С клавиатуры используйте **Tab** и **Shift+Tab** для вкладок,
стрелки для карточек, **Enter** для подтверждения и **Esc** для отмены.
Вкладка **Region** открывает выделение, после которого можно проверить
выбор или выделить область заново.

При прямом запуске `./build/hyprsharepicker` доступны превью мониторов и
рабочих столов для проверки интерфейса. Для выбора окна и запуска
трансляции откройте пикер через портал.

Протоколы Hyprland и wlroots в `protocols/` взяты из
[hyprland-protocols](https://github.com/hyprwm/hyprland-protocols) и
[wlr-protocols](https://github.com/swaywm/wlr-protocols).
