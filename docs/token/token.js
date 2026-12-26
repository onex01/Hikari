"use strict";

const api = "https://api-s.anixsekai.com";
const form = document.querySelector("#sign-in");
const button = document.querySelector("#submit");
const email = document.querySelector("#email");
const password = document.querySelector("#password");
const status = document.querySelector("#status");
const download = document.querySelector("#download");

async function requestJson(path, fields) {
    const response = await fetch(api + path, {
        method: fields ? "POST" : "GET",
        body: fields ? new URLSearchParams(fields) : undefined,
        headers: { Accept: "application/json" },
        cache: "no-store",
        credentials: "omit",
        redirect: "error",
        referrerPolicy: "no-referrer",
        signal: AbortSignal.timeout(30000),
    }).catch(() => {
        throw new Error("Запрос не прошёл: проверьте сеть. Браузер также может скрыть ответ при блокировке CORS.");
    });
    if (response.status === 403) {
        throw new Error("HTTP 403: доступ к API отклонён. Это не ответ о неверном пароле.");
    }
    if (response.status !== 200) throw new Error(`Anixart: HTTP ${response.status}.`);
    const result = await response.json().catch(() => null);
    if (!Number.isSafeInteger(result?.code)) throw new Error("Неожиданный ответ Anixart.");
    return result;
}

function clearDownload() {
    if (!download.hidden) URL.revokeObjectURL(download.href);
    download.removeAttribute("href");
    download.hidden = true;
}

form.addEventListener("submit", async (event) => {
    event.preventDefault();
    if (button.disabled) return;
    clearDownload();
    button.disabled = true;
    status.textContent = "Входим в Anixart…";
    try {
        const pending = requestJson("/auth/signIn", { login: email.value.trim(), password: password.value });
        password.value = "";
        const result = await pending;
        if (result.code === 2) throw new Error("Anixart отклонил адрес почты (код 2).");
        if (result.code === 3) throw new Error("Anixart отклонил пароль (код 3).");
        if (result.code !== 0) throw new Error(`Anixart отклонил вход (код ${result.code}).`);
        const token = result.profileToken?.token;
        if (typeof token !== "string" || token.length < 1 || token.length > 256 || /[^\x21-\x7e]/.test(token)) {
            throw new Error("Anixart не вернул токен в формате Hikari.");
        }
        const profile = await requestJson("/profile/info?" + new URLSearchParams({ token }));
        if (profile.code !== 0) throw new Error(`Anixart не подтвердил токен (код ${profile.code}).`);
        download.href = URL.createObjectURL(new Blob([token, "\n"], { type: "text/plain" }));
        download.hidden = false;
        status.textContent = "Вход подтверждён. Скачайте token.txt.";
    } catch (error) {
        status.textContent = error.message;
    } finally {
        button.disabled = false;
    }
});

window.addEventListener("pagehide", clearDownload);
button.disabled = false;
