# Origen de los componentes

- **Listen AI** se tomó del proyecto local en el commit `3e9daa0e46f7fae4c00a9e60e7189f9adf5a4d95`. Se importaron el código Python, los requisitos y las pruebas. La plantilla `GROQ_API_KEY` se dejó vacía.
- **Overlay** se tomó de la carpeta local `v2.0` el 3 de diciembre de 2026. Se importaron el código C, los lanzadores, el perfil de ejemplo, la especificación, la guía de la API y las pruebas. Se adaptó la espera de Xvfb/Xephyr en `run.sh` para que termine con un diagnóstico si el servidor X falla al arrancar.

Las dos copias viven aquí para compilar tras clonar este único repositorio. El contexto personal de Listen AI, los perfiles locales de Overlay, los entornos virtuales y los archivos de configuración de usuario quedan fuera del paquete.
