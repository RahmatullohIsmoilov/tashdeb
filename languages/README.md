# Translate Tashdeb

Each language is one text file in this folder. You do not need to know C++ or to build Tashdeb.

## Steps

1. Copy [`en.txt`](en.txt) and name the copy after your language, with its [two-letter code](https://en.wikipedia.org/wiki/List_of_ISO_639_language_codes): `uz.txt`, `de.txt`. Use `pt_BR.txt` only if it is for one country. Save it as UTF-8.
2. Put the name of your language, in your language, behind `language =`.
3. Translate what stands to the right of each `=`.
4. Look at it in Tashdeb. The terminal lists every mistake and every text that is not translated yet:

   ```bash
   # Linux
   ./tashdeb --language-file uz.txt

   # Windows
   .\tashdeb.exe --language-file uz.txt
   ```

5. Open a pull request with your file. Nothing else has to be changed: the language appears in the list by itself.

A part of a translation is welcome too. Texts that are missing are shown in English, so delete the lines that you skip, or leave them empty behind the `=`.

## Rules

| In the file | What to do |
|---|---|
| `steps = Steps {count}` | Keep `{count}` exactly as it is. Tashdeb puts a value there. You can move it to where your language needs it. |
| `\n` | Starts a new line. Tooltips need it, or they get too wide. |
| `F10`, `F9`, `Space` | Keep them. They are names of keys. |
| `RIP`, `RSP`, `ALU`, `AGU`, `REP` | Keep them. These are names from the processor manuals. |
| `##` | Not possible in a text. |
| `# ...` at the start of a line | A note for translators. It is never shown. |

- Keep buttons and the texts of the Bit Flow panel short. That panel cuts off what does not fit.
- If a number changes the word next to it in your language, choose a form that is right for every number, such as `Steps: {count}`.
- Arabic, Hebrew and Persian: write normally. Tashdeb joins the letters and draws them from right to left.
- The last part of `en.txt` holds the error messages. Rare errors come from Windows or Linux itself and appear in the language of the system.
- Letters come from the fonts of the system. Scripts that combine letters into new shapes, such as Devanagari, Bengali and Tamil, are not drawn correctly yet.

A mistake cannot break Tashdeb. A text with a mistake is shown in English.

## When a text changes

For developers: add the name of a new text and the number of its values to [`src/ui/text_list.hpp`](../src/ui/text_list.hpp), and its English words to `en.txt`. Other languages show it in English until somebody translates it. If the values of a text change, give it a new name, because the test `language_files` rejects translations with the old ones.

The debugger in `src/backend/` writes its messages in English. The window finds the translation by comparing them with the last part of `en.txt`, so a new or changed message needs exactly the same words there. The test `translated_messages` checks the most common ones.
