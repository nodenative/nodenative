// Lines of JSON from a streamed response (application/x-ndjson), as the MsgSubscriber plugin sends them.

/** Splits the text of a stream into lines: the whole lines of each chunk, the rest kept for the next one */
export class LineSplitter {
  private rest = '';

  push(chunk: string): string[] {
    const lines = (this.rest + chunk).split('\n');
    this.rest = lines.pop() ?? '';
    return lines.filter((line) => line.length > 0);
  }
}

/** An event of a stream: {"seq": 12} alone (the first line, and the heartbeats), or a message */
export interface StreamEvent<T = unknown> {
  seq: number;
  message?: string;
  symbol?: string;
  data?: T;
  lost?: boolean;
}

/**
 * Reads a stream until it ends or the signal aborts it, and calls onEvent for each event. Resolves when the server ends
 * the stream; rejects on an error of the request (status other than 200, network).
 */
export async function readStream(response: Response, onEvent: (event: StreamEvent) => void): Promise<void> {
  if (!response.ok || !response.body) {
    throw new Error(`stream: HTTP ${response.status}`);
  }
  const reader = response.body.pipeThrough(new TextDecoderStream()).getReader();
  const lines = new LineSplitter();
  for (;;) {
    const { value, done } = await reader.read();
    if (done) return;
    for (const line of lines.push(value)) {
      onEvent(JSON.parse(line) as StreamEvent);
    }
  }
}
