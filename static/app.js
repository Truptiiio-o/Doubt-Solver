// State management
let chatHistory = [];
let isStreaming = false;

// DOM Elements
const screenshotImg = document.getElementById('screenshot-img');
const audioPlayer = document.getElementById('audio-player');
const noScreenshotOverlay = document.getElementById('no-screenshot-overlay');
const noAudioOverlay = document.getElementById('no-audio-overlay');
const chatMessages = document.getElementById('chat-messages-id');
const chatInputForm = document.getElementById('chat-input-form');
const chatInputField = document.getElementById('chat-input-field');
const chatSendBtn = document.getElementById('btn-send-id');
const statusText = document.getElementById('status-text');
const statusBadge = document.getElementById('status-badge-id');
const waveformVisualizer = document.getElementById('waveform-visualizer-id');
const imageLightbox = document.getElementById('image-lightbox');
const lightboxImg = document.getElementById('lightbox-img');

// Connect to Server-Sent Events for background triggers
function connectSSE() {
    console.log("[SSE] Connecting to server events...");
    const eventSource = new EventSource('/events');

    eventSource.onmessage = (event) => {
        if (event.data === 'new_doubt') {
            console.log("[SSE] New doubt captured! Refreshing context...");
            handleNewDoubtTrigger();
        } else if (event.data === 'ping') {
            // Keep-alive ping from server
        }
    };

    eventSource.onerror = (err) => {
        console.error("[SSE] EventSource failed. Reconnecting in 3s...", err);
        eventSource.close();
        setTimeout(connectSSE, 3000);
    };
}

// Check initial load context on page load
async function checkInitialContext() {
    try {
        const res = await fetch('/api/context');
        const data = await res.json();
        
        if (data.has_screenshot || data.has_audio) {
            console.log("[Init] Existing context detected, loading doubt...");
            updateContextDisplay(data.has_screenshot, data.has_audio);
            // Trigger explanation for initial context
            explainCurrentDoubt();
        } else {
            console.log("[Init] No context found. Waiting for hotkey trigger.");
        }
    } catch (e) {
        console.error("[Init] Error checking context:", e);
    }
}

// Refresh UI and explain when new doubt triggers
async function handleNewDoubtTrigger() {
    updateStatus("Triggered! Processing doubt...", "processing");
    
    // Quick delay to ensure files are written completely on disk
    await new Promise(r => setTimeout(r, 500));

    // Query server for latest context status
    try {
        const res = await fetch('/api/context');
        const data = await res.json();
        
        updateContextDisplay(data.has_screenshot, data.has_audio);
        
        // Reset chat and trigger explanation
        resetChat();
        explainCurrentDoubt();
    } catch (e) {
        console.error("[Trigger] Error reading trigger status:", e);
        updateStatus("Error reading context", "error");
    }
}

// Update images and audio sources with cache busting
function updateContextDisplay(hasScreenshot, hasAudio) {
    const timestamp = Date.now();
    
    if (hasScreenshot) {
        screenshotImg.src = `/screenshot.png?t=${timestamp}`;
        screenshotImg.style.display = 'block';
        noScreenshotOverlay.style.display = 'none';
    } else {
        screenshotImg.style.display = 'none';
        noScreenshotOverlay.style.display = 'flex';
    }

    if (hasAudio) {
        audioPlayer.src = `/audio.wav?t=${timestamp}`;
        audioPlayer.load();
        audioPlayer.style.display = 'block';
        noAudioOverlay.style.display = 'none';
        waveformVisualizer.style.display = 'flex';
    } else {
        audioPlayer.style.display = 'none';
        noAudioOverlay.style.display = 'flex';
        waveformVisualizer.style.display = 'none';
    }
}

// Update status badge UI
function updateStatus(text, state) {
    statusText.innerText = text;
    statusBadge.className = 'status-badge'; // reset class
    
    const dot = statusBadge.querySelector('.pulse-dot');
    
    if (state === 'processing') {
        statusBadge.classList.add('status-processing');
        dot.style.backgroundColor = 'var(--warning)';
        dot.style.boxShadow = '0 0 8px var(--warning)';
    } else if (state === 'error') {
        statusBadge.classList.add('status-error');
        dot.style.backgroundColor = 'var(--danger)';
        dot.style.boxShadow = '0 0 8px var(--danger)';
    } else {
        // Listening / idle
        dot.style.backgroundColor = 'var(--success)';
        dot.style.boxShadow = '0 0 8px var(--success)';
    }
}

// Explain current doubt (initial trigger call)
function explainCurrentDoubt() {
    appendMessage('assistant', '', true); // Append a loading thinking bubble
    streamExplanation("Analyze the screen and the audio, and explain the lecture segment.");
}

// Call FastAPI to stream response
async function streamExplanation(promptText) {
    if (isStreaming) return;
    isStreaming = true;
    toggleInput(false);

    const activeThinkingBubble = document.getElementById('thinking-bubble');
    const messageContainer = activeThinkingBubble 
        ? activeThinkingBubble.closest('.message') 
        : appendMessage('assistant', '');

    const contentDiv = messageContainer.querySelector('.message-content');
    
    try {
        const response = await fetch('/api/explain', {
            method: 'POST',
            headers: { 'Content-Type': 'application/json' },
            body: JSON.stringify({
                prompt: promptText,
                history: chatHistory
            })
        });

        if (!response.ok) {
            const err = await response.json();
            throw new Error(err.detail || "Server error");
        }

        // Remove thinking bubble
        if (activeThinkingBubble) {
            activeThinkingBubble.remove();
        }

        const reader = response.body.getReader();
        const decoder = new TextDecoder('utf-8');
        let fullText = "";
        let buffer = "";

        while (true) {
            const { value, done } = await reader.read();
            if (done) break;

            buffer += decoder.decode(value, { stream: true });
            
            // Split chunks by SSE format: "data: {json}\n\n"
            const parts = buffer.split('\n\n');
            buffer = parts.pop(); // keep trailing incomplete block in buffer

            for (const part of parts) {
                if (part.startsWith('data: ')) {
                    const rawData = part.substring(6).trim();
                    if (!rawData) continue;
                    
                    const chunk = JSON.parse(rawData);
                    if (chunk.error) {
                        throw new Error(chunk.error);
                    }
                    if (chunk.text) {
                        fullText += chunk.text;
                        // Render markdown HTML
                        contentDiv.innerHTML = marked.parse(fullText);
                        chatMessages.scrollTop = chatMessages.scrollHeight;
                    }
                }
            }
        }

        // Stream complete, save to local chat history
        chatHistory.push({ role: 'user', content: promptText });
        chatHistory.push({ role: 'model', content: fullText });
        
        updateStatus("Listening (Ctrl + Shift + H)", "idle");
    } catch (e) {
        console.error("[Stream] Error streaming Gemini response:", e);
        if (activeThinkingBubble) activeThinkingBubble.remove();
        contentDiv.innerHTML = `<span style="color: var(--danger); font-weight: 600;">Error: ${e.message}</span>`;
        updateStatus("Explanation failed", "error");
    } finally {
        isStreaming = false;
        toggleInput(true);
    }
}

// Send user follow up message
function handleSendMessage(event) {
    event.preventDefault();
    if (isStreaming) return;

    const query = chatInputField.value.trim();
    if (!query) return;

    chatInputField.value = '';
    
    // Render user message in chat
    appendMessage('user', query);
    chatMessages.scrollTop = chatMessages.scrollHeight;
    
    // Render thinking bubble for tutor response
    appendMessage('assistant', '', true);
    chatMessages.scrollTop = chatMessages.scrollHeight;

    updateStatus("AI is writing...", "processing");
    streamExplanation(query);
}

// Helper to append message in chat logs
function appendMessage(role, text, isThinking = false) {
    const msgDiv = document.createElement('div');
    msgDiv.className = `message ${role}`;

    const contentDiv = document.createElement('div');
    contentDiv.className = 'message-content';

    if (isThinking) {
        contentDiv.innerHTML = `
            <div class="thinking-bubble" id="thinking-bubble">
                <span class="dot"></span>
                <span class="dot"></span>
                <span class="dot"></span>
            </div>
        `;
    } else {
        if (role === 'assistant' && text) {
            contentDiv.innerHTML = marked.parse(text);
        } else {
            contentDiv.innerText = text;
        }
    }

    msgDiv.appendChild(contentDiv);
    chatMessages.appendChild(msgDiv);
    return msgDiv;
}

// Enable/Disable form controls
function toggleInput(enabled) {
    chatInputField.disabled = !enabled;
    chatSendBtn.disabled = !enabled;
    if (enabled) {
        chatInputField.focus();
    }
}

// Reset chat log
function resetChat() {
    chatHistory = [];
    chatMessages.innerHTML = `
        <div class="message assistant welcome-message">
            <div class="message-content">
                <p>Chat reset. Let's solve your doubt! Capture context using your hotkey.</p>
            </div>
        </div>
    `;
    toggleInput(false);
}

// Fullscreen screenshot lightbox
function openFullscreen() {
    if (screenshotImg.src && screenshotImg.style.display !== 'none') {
        lightboxImg.src = screenshotImg.src;
        imageLightbox.classList.add('active');
    }
}

function closeFullscreen() {
    imageLightbox.classList.remove('active');
}

// Listen to Escape key to close lightbox
window.addEventListener('keydown', (e) => {
    if (e.key === 'Escape') {
        closeFullscreen();
    }
});

// Audio Visualizer Animation Event Hooks
audioPlayer.addEventListener('play', () => {
    waveformVisualizer.classList.add('playing');
});

audioPlayer.addEventListener('pause', () => {
    waveformVisualizer.classList.remove('playing');
});

audioPlayer.addEventListener('ended', () => {
    waveformVisualizer.classList.remove('playing');
});

// Start application
window.onload = () => {
    checkInitialContext();
    connectSSE();
};
