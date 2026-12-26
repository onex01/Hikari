#!/usr/bin/env python3
"""Create config/token.txt using the Anixart email/password sign-in API."""

import argparse
import getpass
import json
import os
import sys
import urllib.error
import urllib.parse
import urllib.request


BASE = "https://api-s.anixsekai.com"
BODY_LIMIT = 512 * 1024


class NoRedirect(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        return None


def request_json(path, fields=None):
    data = None if fields is None else urllib.parse.urlencode(fields).encode("ascii")
    headers = {"Accept": "application/json", "User-Agent": "HikariToken/1.0"}
    if data is not None:
        headers["Content-Type"] = "application/x-www-form-urlencoded"
    request = urllib.request.Request(BASE + path, data=data, headers=headers)
    with urllib.request.build_opener(NoRedirect()).open(request, timeout=30) as response:
        if response.status != 200 or response.headers.get_content_type() != "application/json":
            raise ValueError("Неожиданный ответ Anixart.")
        body = response.read(BODY_LIMIT + 1)
    if len(body) > BODY_LIMIT:
        raise ValueError("Ответ Anixart превышает лимит.")
    try:
        result = json.loads(body)
    except (ValueError, RecursionError):
        raise ValueError("Anixart вернул некорректный JSON.") from None
    if not isinstance(result, dict) or type(result.get("code")) is not int:
        raise ValueError("В ответе Anixart нет числового кода.")
    return result


def issue_token(email, password):
    result = request_json("/auth/signIn", {"login": email, "password": password})
    code = result["code"]
    if code == 2:
        raise ValueError("Anixart отклонил адрес почты (код 2).")
    if code == 3:
        raise ValueError("Anixart отклонил пароль (код 3).")
    if code != 0:
        raise ValueError(f"Anixart отклонил вход (код {code}).")
    profile_token = result.get("profileToken")
    token = profile_token.get("token") if isinstance(profile_token, dict) else None
    if (not isinstance(token, str) or not 1 <= len(token) <= 256
            or any(not 33 <= ord(char) <= 126 for char in token)):
        raise ValueError("Anixart не вернул токен в формате Hikari.")
    profile = request_json("/profile/info?" + urllib.parse.urlencode({"token": token}))
    if profile["code"] != 0:
        raise ValueError(f"Anixart не подтвердил токен (код {profile['code']}).")
    return token


def main():
    parser = argparse.ArgumentParser(description="Получить config/token.txt для Hikari.")
    parser.parse_args()
    target = os.path.join("config", "token.txt")
    if os.path.lexists(target):
        raise SystemExit("config/token.txt уже существует; файл не изменён.")
    if not sys.stdin.isatty():
        raise SystemExit("Запустите утилиту в терминале для скрытого ввода пароля.")
    try:
        email = input("Почта Anixart: ").strip()
        if "@" not in email:
            raise ValueError("Введите адрес почты Anixart.")
        password = getpass.getpass("Пароль Anixart: ")
        if not password:
            raise ValueError("Введите пароль Anixart.")
        token = issue_token(email, password)
        del password
        os.makedirs("config", mode=0o700, exist_ok=True)
        with open(target, "x", encoding="ascii", opener=lambda path, flags: os.open(path, flags, 0o600)) as file:
            file.write(token + "\n")
    except urllib.error.HTTPError as error:
        if error.code == 403:
            raise SystemExit("HTTP 403: доступ к API отклонён. Это не ответ Anixart о неверном пароле.") from None
        raise SystemExit(f"Anixart: HTTP {error.code}.") from None
    except (urllib.error.URLError, TimeoutError):
        raise SystemExit("Не удалось подключиться к Anixart по HTTPS.") from None
    except ValueError as error:
        raise SystemExit(str(error)) from None
    except (EOFError, KeyboardInterrupt):
        raise SystemExit("Ввод отменён.") from None
    except OSError:
        raise SystemExit("Не удалось записать config/token.txt.") from None
    print("Готово: config/token.txt")


if __name__ == "__main__":
    main()
