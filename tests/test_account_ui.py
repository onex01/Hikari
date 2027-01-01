"""Exercise the real account renderer with recording text output, without GU."""

import os
from pathlib import Path
import shlex
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parent.parent


class AccountUiTests(unittest.TestCase):
    def test_confirmed_and_unconfirmed_identity(self):
        source = (ROOT / "src/catalog_ui.c").read_text()
        start = source.index("static void render_account(")
        end = source.index("static void render(View", start)
        harness = r'''
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "api.h"
typedef struct { int english, notice; } View;
#define TR(ru, en) (view->english ? (en) : (ru))
enum { FAVORITES = 5 };
static const unsigned int accent = 1, white = 2, muted = 3;
static const char *const lists[] = { "Смотрю", "В планах", "Просмотрено", "Отложено", "Брошено", "Избранное" };
static const char *const lists_en[] = { "Watching", "Planning", "Completed", "On hold", "Dropped", "Favorites" };
static struct { int x, y, width; char text[256]; } calls[32];
static int count;
static void ui_font_text(int x, int y, int width, int large, unsigned int color, const char *text)
{
    (void)large; (void)color;
    assert(count < 32 && x >= 0 && x + width <= 480 && y >= 91 && y < 234);
    calls[count].x = x; calls[count].y = y; calls[count].width = width;
    snprintf(calls[count++].text, sizeof(calls[0].text), "%s", text);
}
static void ui_font_wrap(int x, int y, int width, int lines, unsigned int color, const char *text)
{ assert(lines == 2); ui_font_text(x, y, width, 0, color, text); }
static int find(const char *text)
{
    for (int i = 0; i < count; ++i) if (strstr(calls[i].text, text)) return i;
    return -1;
}
'''
        main = r'''
int main(void)
{
    View view = {0};
    Profile profile = {.id = 3763626, .rating = 12345, .sponsor = 1, .watched = 4567,
                       .counts = {1,2,3,4,5}, .favorites = 6};
    snprintf(profile.login, sizeof(profile.login), "current-user");
    for (int english = 0; english <= 1; ++english) {
        view.english = english;
        count = 0;
        render_account(&view, &profile);
        assert(find("ID Anixart 3763626") >= 0);
        assert(find(english ? "Verified / Sponsor" : "Подтверждён / Спонсор") >= 0);
        int rating = find(english ? "Rating" : "Рейтинг");
        int watched = find(english ? "Episodes watched" : "Просмотрено серий");
        assert(rating >= 0 && watched >= 0);
        assert(calls[rating].x + calls[rating].width <= calls[watched].x);
        assert(find("current-user") >= 0);
        profile.sponsor = 0;
        count = 0;
        render_account(&view, &profile);
        assert(find(english ? "Profile verified" : "Профиль подтверждён") >= 0);
        profile.sponsor = 1;
    }
    profile.id = 2147483647;
    profile.rating = 2147483647;
    profile.watched = 2147483647;
    count = 0;
    render_account(&view, &profile);
    assert(find("ID Anixart 2147483647") >= 0);
    for (int english = 0; english <= 1; ++english) {
        view.english = english;
        for (int failure = 0; failure <= 1; ++failure) {
            view.notice = failure ? -1 : 0;
            profile.id = 0;
            count = 0;
            render_account(&view, &profile);
            assert(find(english ? "Profile not verified yet" : "Профиль ещё не подтверждён") >= 0);
            assert(find("ID Anixart") < 0);
            assert(find(english ? "Profile verified" : "Профиль подтверждён") < 0);
            assert(find(english ? "Episodes watched" : "Просмотрено серий") < 0);
            assert(find(english ? "SELECT  Verify profile ID" : "SELECT  Проверить ID профиля") >= 0);
            assert((find(english ? "Could not verify profile" : "Не удалось подтвердить профиль") >= 0) == failure);
        }
    }
    return 0;
}
'''
        sdk = Path(os.environ.get("PSPDEV", "/mnt/LinuxFile/Github/tmp/Hikari/pspdev"))
        with tempfile.TemporaryDirectory(prefix="hikari-account-ui-") as directory:
            path = Path(directory)
            (path / "account.c").write_text(harness + source[start:end] + main)
            compiler = shlex.split(os.environ.get("CC", "cc"))
            built = subprocess.run(compiler + ["-std=c11", "-Wall", "-Wextra", "-Werror",
                "-I", str(ROOT / "src"), "-idirafter", str(sdk / "psp/include"),
                str(path / "account.c"), "-o", str(path / "account")], capture_output=True, text=True)
            self.assertEqual(built.returncode, 0, built.stderr)
            run = subprocess.run([str(path / "account")], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, run.stderr)


if __name__ == "__main__":
    unittest.main()
