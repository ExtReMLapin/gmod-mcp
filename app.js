// Progressive enhancement only: without JavaScript the commands are still shown, without Copy buttons.
(function () {
  "use strict";
  // Copy buttons next to each command, with a spoken confirmation.
  var live = document.createElement("p");
  live.className = "sr";
  live.setAttribute("aria-live", "polite");
  document.body.appendChild(live);
  Array.prototype.forEach.call(document.querySelectorAll(".cmd"), function (box) {
    var code = box.querySelector("code");
    if (!code || !navigator.clipboard) return;
    var b = document.createElement("button");
    b.type = "button";
    b.className = "copy";
    b.textContent = "Copy";
    b.setAttribute("aria-label", "Copy: " + code.textContent);
    b.addEventListener("click", function () {
      navigator.clipboard.writeText(code.textContent).then(function () {
        b.textContent = "Copied";
        live.textContent = "Copied to the clipboard";
        setTimeout(function () { b.textContent = "Copy"; live.textContent = ""; }, 2000);
      });
    });
    box.appendChild(b);
  });
})();
