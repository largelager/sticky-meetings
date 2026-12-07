FROM nvidia/cuda:12.3.2-cudnn9-runtime-ubuntu22.04
RUN apt-get update && apt-get install -y --no-install-recommends python3 python3-pip \
    && rm -rf /var/lib/apt/lists/*
RUN python3 -m pip install --no-cache-dir faster-whisper==1.2.1 ctranslate2==4.6.0
WORKDIR /app
COPY app.py pipeline.py ./
EXPOSE 8765
CMD ["python3", "-u", "app.py"]
