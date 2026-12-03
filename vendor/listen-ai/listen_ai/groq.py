import asyncio
import io
import json
import math
import time
import wave
from email.utils import parsedate_to_datetime

import httpx

from .audio import RATE
from .config import Settings

GROQ_URL = "https://api.groq.com/openai/v1/"
MAX_RETRY_WAIT = 60
GPT_OSS_MODELS = {"openai/gpt-oss-20b", "openai/gpt-oss-120b"}


class GroqError(Exception):
    pass


class RateLimited(GroqError):
    def __init__(self, seconds: float):
        self.seconds = seconds
        super().__init__(f"Límite de Groq. Próximo intento disponible en {math.ceil(seconds)} s.")


def retry_delay(header: str | None) -> float:
    if header:
        try:
            seconds = float(header)
        except ValueError:
            try:
                seconds = parsedate_to_datetime(header).timestamp() - time.time()
            except (ValueError, TypeError, OverflowError):
                return 5
        if math.isfinite(seconds):
            return max(1, seconds)
    return 5


def pcm_to_wav(pcm: bytes) -> bytes:
    buffer = io.BytesIO()
    with wave.open(buffer, "wb") as wav:
        wav.setparams((1, 2, RATE, 0, "NONE", "not compressed"))
        wav.writeframes(pcm)
    return buffer.getvalue()


class Groq:
    def __init__(self, settings: Settings, client: httpx.AsyncClient, notice):
        self.settings = settings
        self.client = client
        self.notice = notice
        self.cooldown: dict[str, float] = {}

    @staticmethod
    def client_for(api_key: str) -> httpx.AsyncClient:
        return httpx.AsyncClient(
            base_url=GROQ_URL, headers={"Authorization": f"Bearer {api_key}"},
            timeout=httpx.Timeout(25, connect=5),
        )

    def check_status(self, response: httpx.Response, endpoint: str) -> None:
        status = response.status_code
        if status == 429:
            delay = retry_delay(response.headers.get("retry-after"))
            self.cooldown[endpoint] = asyncio.get_running_loop().time() + delay
            raise RateLimited(delay)
        if status in (401, 403):
            raise GroqError("Groq rechazó la credencial. Revisa GROQ_API_KEY y sus permisos.")
        if status in (400, 404, 422):
            raise GroqError(f"Groq rechazó la solicitud (HTTP {status}). Revisa los modelos configurados.")
        if status >= 400:
            raise GroqError(f"Groq devolvió HTTP {status}.")

    async def wait_for_quota(self, endpoint: str) -> None:
        remaining = self.cooldown.get(endpoint, 0) - asyncio.get_running_loop().time()
        if remaining > MAX_RETRY_WAIT:
            raise RateLimited(remaining)
        if remaining > 0:
            await asyncio.sleep(remaining)

    async def models(self) -> set[str]:
        try:
            response = await self.client.get("models")
            self.check_status(response, "models")
            return {item["id"] for item in response.json()["data"]}
        except httpx.RequestError as exc:
            raise GroqError("No se pudo conectar con Groq. Revisa la conexión.") from exc
        except (ValueError, TypeError, KeyError) as exc:
            raise GroqError("Groq devolvió un catálogo de modelos inválido.") from exc

    async def transcribe(self, pcm: bytes) -> str:
        endpoint = "audio/transcriptions"
        fields = {
            "model": self.settings.stt_model, "response_format": "verbose_json",
            "temperature": "0",
        }
        if self.settings.stt_language:
            fields["language"] = self.settings.stt_language
        if self.settings.stt_prompt:
            fields["prompt"] = self.settings.stt_prompt
        payload = pcm_to_wav(pcm)

        for attempt in range(2):
            await self.wait_for_quota(endpoint)
            try:
                response = await self.client.post(
                    endpoint, data=fields, files={"file": ("speech.wav", payload, "audio/wav")},
                )
                self.check_status(response, endpoint)
                data = response.json()
                if isinstance(data.get("segments"), list):
                    return " ".join(
                        item["text"].strip() for item in data["segments"]
                        if not (
                            item.get("no_speech_prob", 0) >= 0.6
                            and item.get("avg_logprob", -2) < -1.0
                        )
                    ).strip()
                return data.get("text", "").strip()
            except RateLimited as exc:
                if attempt or exc.seconds > MAX_RETRY_WAIT:
                    raise
                self.notice(str(exc))
            except (httpx.ConnectError, httpx.ConnectTimeout) as exc:
                if attempt:
                    raise GroqError("No se pudo conectar para transcribir el audio.") from exc
                await asyncio.sleep(0.5)
            except httpx.RequestError as exc:
                raise GroqError("Se interrumpió la solicitud de transcripción a Groq.") from exc
            except (ValueError, AttributeError, TypeError, KeyError) as exc:
                raise GroqError("Groq devolvió una transcripción inválida.") from exc

    async def stream_reply(self, messages):
        endpoint = "chat/completions"
        payload = {
            "model": self.settings.chat_model, "messages": messages,
            "stream": True, "temperature": 0.3, "max_completion_tokens": 512,
        }
        if self.settings.chat_model in GPT_OSS_MODELS:
            payload.update(reasoning_effort="low", include_reasoning=False)
        for attempt in range(2):
            await self.wait_for_quota(endpoint)
            try:
                async with self.client.stream("POST", endpoint, json=payload) as response:
                    self.check_status(response, endpoint)
                    async for line in response.aiter_lines():
                        if not line.startswith("data:"):
                            continue
                        data = line.removeprefix("data:").strip()
                        if data == "[DONE]":
                            return
                        event = json.loads(data)
                        if "error" in event:
                            raise GroqError("Groq interrumpió la generación.")
                        for choice in event.get("choices", []):
                            content = choice.get("delta", {}).get("content")
                            if content:
                                yield content
                    raise GroqError("La respuesta de Groq terminó antes de completarse.")
            except RateLimited as exc:
                if attempt or exc.seconds > MAX_RETRY_WAIT:
                    raise
                self.notice(str(exc))
            except (httpx.ConnectError, httpx.ConnectTimeout) as exc:
                if attempt:
                    raise GroqError("No se pudo conectar para generar la respuesta.") from exc
                await asyncio.sleep(0.5)
            except httpx.RequestError as exc:
                raise GroqError("Se interrumpió la conexión con Groq durante la respuesta.") from exc
            except (ValueError, AttributeError, TypeError) as exc:
                raise GroqError("Groq devolvió una respuesta inválida.") from exc
