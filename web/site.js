// Adapted from GPT Printer. See assets/GPT-Printer-MIT.txt.
function showSection() {
  const section = document.getElementById(location.hash.slice(1));
  if (section?.tagName === "DETAILS") section.open = true;
}
showSection();
window.addEventListener("hashchange", showSection);

const viewer = document.querySelector("dialog");
if (viewer.showModal) {
  for (const link of document.querySelectorAll("[data-zoom]")) {
    link.addEventListener("click", (event) => {
      if (event.metaKey || event.ctrlKey || event.shiftKey || event.altKey) return;
      event.preventDefault();
      viewer.showModal();
    });
  }
  viewer.addEventListener("click", (event) => {
    if (event.target === viewer) viewer.close();
  });
}

for (const block of document.querySelectorAll(".terminal")) {
  const command = block.querySelector("code");
  const button = document.createElement("button");
  button.type = "button";
  button.setAttribute("aria-label", "Copy " + command.textContent);
  button.innerHTML = '<svg class="icon" aria-hidden="true"><use href="#copy"/></svg>';
  const status = document.createElement("span");
  status.setAttribute("role", "status");
  let reset;
  button.addEventListener("click", async () => {
    try {
      await navigator.clipboard.writeText(command.textContent);
      status.textContent = "Copied";
    } catch {
      const selection = window.getSelection();
      selection.selectAllChildren(command);
      status.textContent = "Press Ctrl+C";
    }
    clearTimeout(reset);
    reset = setTimeout(() => { status.textContent = ""; }, 2500);
  });
  block.append(button, status);
}
