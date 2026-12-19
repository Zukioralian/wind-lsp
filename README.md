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
- Автодополнение ключевых слов, локальных и проектных функций и глобов (`completion`)
- Переход к определению по всему проекту, а не только в открытом файле (`definition`)
- Поиск использований (`references`) и переименование по всем файлам рабочей папки (`rename`)
- Подсказка с сигнатурой функции или объявлением глоба при наведении (`hover`)
- Подсказка параметров при вызове функции (`signatureHelp`, по `(` и `,`)
- Список символов файла (`documentSymbol`) и поиск символов по проекту (`workspace/symbol`)
- Позиции считаются в UTF-16 code units, как требует LSP: кириллица и эмодзи в строке не сдвигают столбцы

## Индекс проекта

При `initialize` сервер берёт `rootUri` (или `rootPath`), рекурсивно собирает `.wnd` в рабочей папке и разбирает объявления `func.имя(...)` и `global тип.имя`. Открытые буферы подменяют версию файла на диске, поэтому `references` и `rename` видят несохранённые правки. Пропускаются скрытые папки, `node_modules`, `target` и `build`; лимиты: 256 файлов, 4096 символов.

`rename` меняет только идентификаторы, которые сервер нашёл в индексе. Вызовы функций из `.windbind` (`c.import`) в индекс не входят, их переименование вернёт `null`.

## Тесты

`make test` собирает сервер и гоняет `tests/test_lsp.py`: настоящий JSON-RPC по stdin/stdout на временном проекте, проверки UTF-16 позиций, определения, hover, completion, символов, references, rename, signatureHelp, диагностики и ответа на неизвестный метод.

## Подключение к редакторам

- **Kate / KWrite**: скопируй `editors/kate/wind.xml` в `~/.local/share/org.kde.syntax-highlighting/syntax/` и настрой `wind-lsp` в `~/.config/kate/lspclient/settings.json`.
- **VS Code**: скопируй `editors/vscode` в `~/.vscode/extensions/wind-lang` (нужен `wind-lsp` и `wind` в `PATH`).

> [!NOTE]
> Экспериментальный проект, может работать не стабильно.
> created by gemini
