# wind-lsp

Language Server Protocol сервер для языка Wind на C.

## Зависимости

- `gcc`, `make`
- `wind` (в `PATH` или передать путь первым аргументом)

## Сборка и запуск

```sh
make
./wind-lsp ../bin/wind
```

## Возможности

- Диагностика в реальном времени через `wind check --stdin --diag-json` (`didOpen`, `didChange`, `didSave`)
- Автодополнение ключевых слов и функций (`completion`)
- Переход к определению функции (`definition`)
- Подсказка с сигнатурой функции или глобальной переменной при наведении (`hover`)
- Список символов файла (`documentSymbol`)

## Подключение к редакторам

- **Kate / KWrite**: скопируй `editors/kate/wind.xml` в `~/.local/share/org.kde.syntax-highlighting/syntax/` и настрой `wind-lsp` в `~/.config/kate/lspclient/settings.json`.
- **VS Code**: скопируй `editors/vscode` в `~/.vscode/extensions/wind-lang` (нужен `wind-lsp` и `wind` в `PATH`).

> [!NOTE]
> Экспериментальный проект, может работать не стабильно.
> created by gemini
