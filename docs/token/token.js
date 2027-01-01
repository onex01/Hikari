"use strict";

const api = "https://api-s.anixsekai.com";
const form = document.querySelector("#sign-in");
const button = document.querySelector("#submit");
const email = document.querySelector("#email");
const password = document.querySelector("#password");
const status = document.querySelector("#status");
const download = document.querySelector("#download");
const account = document.querySelector("#account");
const phoneStart = document.querySelector("#phone-start");
const phoneSession = document.querySelector("#phone-session");
const phoneLink = document.querySelector("#phone-link");
const phoneCancel = document.querySelector("#phone-cancel");
const pin = document.querySelector("#pin");
const canvas = document.querySelector("#qr");
const registration = document.querySelector("#registration");
const signUp = document.querySelector("#sign-up");
const register = document.querySelector("#register");
const newLogin = document.querySelector("#new-login");
const newEmail = document.querySelector("#new-email");
const newPassword = document.querySelector("#new-password");
const verification = document.querySelector("#verification");
const verify = document.querySelector("#verify");
const emailCode = document.querySelector("#email-code");
const confirm = document.querySelector("#confirm");
const registerCancel = document.querySelector("#register-cancel");
let signInAttempt;
let phoneAttempt;
let registrationAttempt;

async function requestJson(path, fields, signal = AbortSignal.timeout(30000), headers = {}) {
    const response = await fetch(api + path, {
        method: fields ? "POST" : "GET",
        body: fields ? new URLSearchParams(fields) : undefined,
        headers: { Accept: "application/json", ...headers },
        cache: "no-store",
        credentials: "omit",
        redirect: "error",
        referrerPolicy: "no-referrer",
        signal,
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
    account.textContent = "";
    account.hidden = true;
}

function setBusy(busy) {
    button.disabled = phoneStart.disabled = register.disabled = busy || Boolean(registrationAttempt);
    confirm.disabled = registerCancel.disabled = busy;
}

async function offerToken(result, signal) {
    clearDownload();
    signal?.throwIfAborted();
    const token = result.profileToken?.token;
    const id = result.profile?.id;
    if (result.code !== 0 || typeof token !== "string" || token.length < 1 || token.length > 256 || /[^\x21-\x7e]/.test(token)) {
        throw new Error("Anixart не вернул токен в формате Hikari.");
    }
    if (!Number.isSafeInteger(id) || id < 1 || id > 2147483647) {
        throw new Error("Anixart не вернул ID профиля. Начните вход заново.");
    }
    const resultProfile = await requestJson(`/profile/${id}?` + new URLSearchParams({ token }), undefined, signal);
    signal?.throwIfAborted();
    if (resultProfile.code !== 0) throw new Error(`Anixart не подтвердил профиль (код ${resultProfile.code}).`);
    if (resultProfile.is_my_profile !== true || resultProfile.profile?.id !== id) {
        throw new Error("Anixart не подтвердил владельца профиля. Начните вход заново.");
    }
    const login = typeof resultProfile.profile.login === "string" && resultProfile.profile.login.trim() ?
        resultProfile.profile.login : "Профиль Anixart";
    account.textContent = `${login} · ID Anixart ${id}`;
    account.hidden = false;
    download.href = URL.createObjectURL(new Blob([token, "\n"], { type: "text/plain" }));
    download.hidden = false;
    status.textContent = "Вход подтверждён. Проверьте никнейм и ID аккаунта перед скачиванием token.txt.";
}

function drawQr(url) {
    const code = qrcode(0, "M");
    code.addData(url);
    code.make();
    const count = code.getModuleCount();
    const scale = 6;
    const margin = 4;
    canvas.width = canvas.height = (count + 2 * margin) * scale;
    const context = canvas.getContext("2d");
    context.fillStyle = "white";
    context.fillRect(0, 0, canvas.width, canvas.height);
    context.fillStyle = "black";
    for (let row = 0; row < count; ++row) {
        for (let column = 0; column < count; ++column) {
            if (code.isDark(row, column)) context.fillRect((column + margin) * scale, (row + margin) * scale, scale, scale);
        }
    }
}

function closePhoneSession() {
    if (phoneAttempt) {
        phoneAttempt.controller.abort();
        clearTimeout(phoneAttempt.timer);
        phoneAttempt = undefined;
    }
    phoneSession.hidden = true;
    phoneLink.removeAttribute("href");
    pin.textContent = "";
    canvas.width = 0;
    setBusy(false);
}

async function pollPhone(attempt) {
    const { controller, expires, interval, fields } = attempt;
    try {
        const remaining = expires - Date.now();
        if (remaining <= 0) throw new Error("Срок действия QR-кода истёк. Начните вход заново.");
        const result = await requestJson("/auth/qr/status", fields, AbortSignal.any([
            controller.signal, AbortSignal.timeout(Math.min(30000, remaining)),
        ]));
        if (controller.signal.aborted) return;
        if (Date.now() >= expires || result.code === 2) throw new Error("Срок действия QR-кода истёк. Начните вход заново.");
        if (result.code === 3) throw new Error("Вход отклонён в приложении Anixart.");
        if (result.code !== 0) throw new Error(`Anixart отклонил QR-вход (код ${result.code}).`);
        if (result.status === 2) {
            await offerToken(result, AbortSignal.any([controller.signal, AbortSignal.timeout(30000)]));
            if (!controller.signal.aborted) closePhoneSession();
            return;
        }
        if (result.status !== 0 && result.status !== 1) throw new Error("Неизвестное состояние QR-входа.");
        status.textContent = result.status === 1 ? "QR-код открыт. Подтвердите вход в Anixart." : "Ожидаем, пока вы откроете QR-код…";
        attempt.timer = setTimeout(() => pollPhone(attempt), interval);
    } catch (error) {
        if (controller.signal.aborted) return;
        status.textContent = error.message;
        closePhoneSession();
    }
}

phoneStart.addEventListener("click", async () => {
    if (phoneStart.disabled) return;
    clearDownload();
    setBusy(true);
    status.textContent = "Создаём запрос на вход в Anixart…";
    const controller = new AbortController();
    const attempt = { controller };
    phoneAttempt = attempt;
    try {
        const result = await requestJson("/auth/qr/create", { device: "Hikari (браузер)" },
            AbortSignal.any([controller.signal, AbortSignal.timeout(30000)]));
        if (controller.signal.aborted) return;
        if (result.code !== 0) throw new Error(`Anixart не создал запрос QR-входа (код ${result.code}).`);
        const { key, secret, pin: code, expires_in: ttl, poll_interval: interval } = result;
        if (typeof key !== "string" || !/^[a-zA-Z0-9_-]{1,128}$/.test(key) ||
            typeof secret !== "string" || !/^[a-zA-Z0-9_-]{1,128}$/.test(secret) ||
            typeof code !== "string" || !/^\d{4}$/.test(code) ||
            !Number.isSafeInteger(ttl) || ttl < 1 || ttl > 600 ||
            !Number.isSafeInteger(interval) || interval < 1 || interval > ttl) {
            throw new Error("Anixart вернул неполные данные QR-входа.");
        }
        const url = "https://anixart-app.com/sign-in/qr?" + new URLSearchParams({ key });
        phoneLink.href = url;
        pin.textContent = code;
        drawQr(url);
        phoneSession.hidden = false;
        attempt.fields = { key, secret };
        attempt.expires = Date.now() + ttl * 1000;
        attempt.interval = interval * 1000;
        status.textContent = "Ожидаем, пока вы откроете QR-код…";
        attempt.timer = setTimeout(() => pollPhone(attempt), attempt.interval);
    } catch (error) {
        if (controller.signal.aborted) return;
        status.textContent = error.message;
        closePhoneSession();
    }
});

phoneCancel.addEventListener("click", () => {
    closePhoneSession();
    status.textContent = "Запрос входа закрыт. Можно начать новый.";
});

function clearRegistration() {
    registrationAttempt = undefined;
    signUp.hidden = false;
    verification.hidden = true;
    newPassword.value = emailCode.value = "";
}

signUp.addEventListener("submit", async (event) => {
    event.preventDefault();
    if (register.disabled) return;
    clearDownload();
    setBusy(true);
    status.textContent = "Запрашиваем код подтверждения…";
    const fields = { login: newLogin.value.trim(), email: newEmail.value.trim(), password: newPassword.value };
    newPassword.value = "";
    try {
        const result = await requestJson("/auth/signUp", fields, undefined, { "X-Long-Code": "1" });
        if (result.code === 5) throw new Error("Этот никнейм уже занят. Выберите другой.");
        if (result.code === 6) throw new Error("На эту почту уже зарегистрирован аккаунт Anixart. Используйте вход.");
        if (result.code === 7 && !result.hash) throw new Error("Код уже отправлен. Дождитесь письма или завершите регистрацию в Anixart.");
        if (result.code !== 0 && result.code !== 7) throw new Error(`Anixart отклонил регистрацию (код ${result.code}).`);
        if (typeof result.hash !== "string" || !result.hash || result.hash.length > 1024) {
            throw new Error("Anixart не вернул данные подтверждения регистрации.");
        }
        const length = result.code_length === 4 ? 4 : 5;
        registrationAttempt = { ...fields, hash: result.hash };
        emailCode.pattern = `[0-9]{${length}}`;
        emailCode.maxLength = length;
        signUp.hidden = true;
        verification.hidden = false;
        status.textContent = "Введите код из письма Anixart.";
        emailCode.focus();
    } catch (error) {
        status.textContent = error.message;
    } finally {
        setBusy(false);
    }
});

verify.addEventListener("submit", async (event) => {
    event.preventDefault();
    if (confirm.disabled || !registrationAttempt) return;
    setBusy(true);
    const fields = registrationAttempt;
    try {
        const result = await requestJson("/auth/verify", { ...fields, code: emailCode.value });
        if (result.code !== 0) throw new Error(`Не удалось подтвердить регистрацию (код Anixart ${result.code}). Проверьте код из письма.`);
        clearRegistration();
        registration.open = false;
        email.value = fields.email;
        status.textContent = "Аккаунт создан. Войдите с почтой и паролем, чтобы скачать token.txt.";
        password.focus();
    } catch (error) {
        status.textContent = error.message;
    } finally {
        setBusy(false);
    }
});

registerCancel.addEventListener("click", () => {
    clearRegistration();
    setBusy(false);
    status.textContent = "Запрос регистрации закрыт.";
});

form.addEventListener("submit", async (event) => {
    event.preventDefault();
    if (button.disabled) return;
    clearDownload();
    setBusy(true);
    status.textContent = "Входим в Anixart…";
    const controller = new AbortController();
    signInAttempt = controller;
    const signal = AbortSignal.any([controller.signal, AbortSignal.timeout(30000)]);
    try {
        const pending = requestJson("/auth/signIn", { login: email.value.trim(), password: password.value }, signal);
        password.value = "";
        const result = await pending;
        if (controller.signal.aborted) return;
        signal.throwIfAborted();
        if (result.code === 2) throw new Error("Anixart отклонил логин или почту (код 2).");
        if (result.code === 3) throw new Error("Anixart отклонил пароль (код 3).");
        if (result.code !== 0) throw new Error(`Anixart отклонил вход (код ${result.code}).`);
        await offerToken(result, signal);
    } catch (error) {
        if (!controller.signal.aborted) {
            status.textContent = signal.aborted ? "Время ожидания истекло. Начните вход заново." : error.message;
        }
    } finally {
        signInAttempt = undefined;
        setBusy(false);
    }
});

window.addEventListener("pagehide", () => {
    signInAttempt?.abort();
    clearRegistration();
    closePhoneSession();
    clearDownload();
});
setBusy(false);
