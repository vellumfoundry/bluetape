const movie = document.querySelector("#movie");
const video = movie.querySelector("video");
const still = document.querySelector("#still");

// Preserve the direct file links for new tabs and browsers without dialogs.
function opensNewTab(event) {
  return event.metaKey || event.ctrlKey || event.shiftKey || event.altKey;
}

for (const dialog of [still, movie]) {
  dialog.querySelector("button").addEventListener("click", () => dialog.close());
  dialog.addEventListener("click", event => {
    if (event.target === dialog) dialog.close();
  });
}
for (const link of document.querySelectorAll(".watch, .cassette")) link.addEventListener("click", event => {
  if (!movie.showModal || opensNewTab(event)) return;
  event.preventDefault();
  movie.showModal();
  video.play().catch(() => {
    // The native controls still work if playback requires another gesture.
  });
});
movie.addEventListener("close", () => {
  video.pause();
  video.currentTime = 0;
});
window.addEventListener("pagehide", () => video.pause());

const selectors = [...document.querySelectorAll(".selectors a")];
const articles = document.querySelectorAll(".notes article");
const screenLink = document.querySelector(".screen");
const preview = screenLink.querySelector("img");
const number = document.querySelector(".index .number");
const arrows = document.querySelector(".arrows");
const zoomed = still.querySelector("img");
let current = 0;

function selectScreen(index) {
  current = (index + selectors.length) % selectors.length;
  const link = selectors[current];
  const name = link.textContent.trim();
  selectors.forEach((item, i) => {
    if (i === current) item.setAttribute("aria-current", "true");
    else item.removeAttribute("aria-current");
    articles[i].hidden = i !== current;
  });
  preview.src = link.getAttribute("href").replace("img/", "assets/").replace(".png", ".webp");
  preview.alt = articles[current].dataset.alt;
  screenLink.href = link.href;
  screenLink.setAttribute("aria-label", `Enlarge ${name} screenshot`);
  number.textContent = String(current + 1).padStart(2, "0");
}

selectors.forEach((link, i) => {
  link.addEventListener("click", event => {
    if (opensNewTab(event)) return;
    event.preventDefault();
    selectScreen(i);
  });
  link.addEventListener("keydown", event => {
    const destinations = { ArrowLeft: i - 1, ArrowRight: i + 1, Home: 0, End: selectors.length - 1 };
    if (destinations[event.key] === undefined) return;
    event.preventDefault();
    selectScreen(destinations[event.key]);
    selectors[current].focus();
  });
});
arrows.firstElementChild.addEventListener("click", () => selectScreen(current - 1));
arrows.lastElementChild.addEventListener("click", () => selectScreen(current + 1));
arrows.hidden = false;
screenLink.addEventListener("click", event => {
  if (!still.showModal || opensNewTab(event)) return;
  event.preventDefault();
  still.querySelector(".dialog-bar span").textContent = selectors[current].textContent.trim();
  zoomed.alt = preview.alt;
  zoomed.src = screenLink.href;
  still.showModal();
  zoomed.parentElement.scrollLeft = 0;
});
